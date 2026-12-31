// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Manual headless integration test with the Vulkan validation layer: the texture cache decodes ASTC
// textures and compresses them to BC1, BC3 and BC7 on the GPU. The blocks are read back, decoded on
// the CPU and compared with the ASTC texels, next to the blocks of the CPU encoders.
// "bench" as a second argument also times a large texture on both paths.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../astc_spec/astc_blocks.h"
#include "common/div_ceil.h"
#include "common/dynamic_library.h"
#include "module_common/log.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/texture_cache/decode_bc.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/textures/astc.h"
#include "yuzu_video_core/textures/bcn.h"
#include "yuzu_video_core/textures/decoders.h"
#include "yuzu_video_core/vulkan_common/vulkan_instance.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

using VideoCore::Surface::PixelFormat;

int failures = 0;
void Check(bool ok, const std::string& message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
        ++failures;
    }
}

std::atomic<unsigned> validation_errors{};
VKAPI_ATTR VkBool32 VKAPI_CALL Validation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                          VkDebugUtilsMessageTypeFlagsEXT,
                                          const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        ++validation_errors;
        std::fprintf(stderr, "VALIDATION: %s\n", data->pMessage);
    }
    return VK_FALSE;
}

const char* Name(AstcRecompression mode) {
    return mode == AstcRecompression::Bc1 ? "BC1" : mode == AstcRecompression::Bc3 ? "BC3" : "BC7";
}

/// What the texture shows: colour ramps with a texture, or cut-out shapes with soft edges
enum class Content { Opaque, CutOut };

AstcSpec::Block MakeBlock(Content content, uint32_t x, uint32_t y, uint32_t salt,
                          std::mt19937& rng) {
    const auto wave = [&](float fx, float fy, float phase) {
        const float value = std::sin(static_cast<float>(x) * fx + static_cast<float>(y) * fy +
                                     phase + static_cast<float>(salt));
        return static_cast<uint32_t>(118.0f + value * 90.0f);
    };
    std::array<uint32_t, 16> weights;
    for (uint32_t i = 0; i < 16; ++i) {
        weights[i] = std::min<uint32_t>((i % 4 + i / 4) / 2 + rng() % 2, 3);
    }
    if (content == Content::CutOut) {
        // Luminance and alpha: outside, inside or across an edge
        const uint32_t kind = (x / 3 + y / 2 + salt) % 3;
        const uint32_t a0 = kind == 1 ? 255 : 0;
        const uint32_t a1 = kind == 0 ? 0 : 255;
        const uint32_t l = wave(0.3f, 0.2f, 0.0f);
        return AstcSpec::MakeLA("", l, std::min(l + 30, 255u), a0, a1, weights, 2, false).block;
    }
    const uint32_t r = wave(0.21f, 0.11f, 0.0f), g = wave(0.08f, 0.17f, 1.0f),
                   b = wave(0.13f, -0.1f, 2.0f);
    return AstcSpec::MakeRGB("", {r, r + 24, g, g + 30, b, b + 14}, weights, 2, false).block;
}

struct Texture {
    VideoCommon::ImageInfo info;
    std::vector<uint8_t> guest;                ///< Block linear ASTC, as the game stores it
    std::vector<std::vector<uint8_t>> levels;  ///< Its texels, RGBA8, every layer of each level
    std::vector<uint8_t> linear;               ///< The same ASTC blocks in rows, for the CPU
    std::vector<VideoCommon::BufferImageCopy> copies; ///< Of the levels in `linear`
};

Texture MakeTexture(PixelFormat format, uint32_t width, uint32_t height, int32_t levels,
                    int32_t layers, Content content, uint32_t salt) {
    Texture result;
    VideoCommon::ImageInfo& info = result.info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {width, height, 1};
    info.block = {0, 2, 0};
    info.resources.levels = levels;
    info.resources.layers = layers;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    result.guest.resize(VideoCommon::CalculateGuestSizeInBytes(info));
    const uint32_t bw = VideoCore::Surface::DefaultBlockWidth(format);
    const uint32_t bh = VideoCore::Surface::DefaultBlockHeight(format);
    std::mt19937 rng{salt};
    for (const VideoCommon::SwizzleParameters& swizzle : VideoCommon::FullUploadSwizzles(info)) {
        const uint32_t w = std::max(width >> swizzle.level, 1U);
        const uint32_t h = std::max(height >> swizzle.level, 1U);
        const uint32_t tiles_x = Common::DivCeil(w, bw), tiles_y = Common::DivCeil(h, bh);
        std::vector<uint8_t>& texels = result.levels.emplace_back(size_t{w} * h * layers * 4);
        result.copies.push_back({
            .buffer_offset = result.linear.size(),
            .buffer_size = size_t{tiles_x} * tiles_y * 16 * layers,
            .buffer_row_length = tiles_x * bw,
            .buffer_image_height = tiles_y * bh,
            .image_subresource{swizzle.level, 0, layers},
            .image_offset{},
            .image_extent{w, h, 1},
        });
        for (int32_t layer = 0; layer < layers; ++layer) {
            std::vector<uint8_t> linear(size_t{tiles_x} * tiles_y * 16);
            for (uint32_t i = 0; i < tiles_x * tiles_y; ++i) {
                const AstcSpec::Block block =
                    MakeBlock(content, i % tiles_x, i / tiles_x, salt + layer, rng);
                std::memcpy(linear.data() + i * 16, block.data(), 16);
            }
            result.linear.insert(result.linear.end(), linear.begin(), linear.end());
            Tegra::Texture::ASTC::Decompress(
                linear, w, h, 1, bw, bh, std::span{texels}.subspan(size_t{w} * h * 4 * layer),
                VideoCore::Surface::IsPixelFormatSRGB(format));
            Tegra::Texture::SwizzleTexture(
                std::span{result.guest}.subspan(swizzle.buffer_offset +
                                                size_t{info.layer_stride} * layer),
                linear, 16, tiles_x, tiles_y, 1, swizzle.block.height, swizzle.block.depth,
                VideoCommon::CalculateLevelStrideAlignment(info, swizzle.level));
        }
    }
    return result;
}

std::vector<uint8_t> DecodeBlocks(std::span<const uint8_t> blocks, uint32_t width, uint32_t height,
                                  AstcRecompression mode) {
    const PixelFormat format = mode == AstcRecompression::Bc1   ? PixelFormat::BC1_RGBA_UNORM
                               : mode == AstcRecompression::Bc3 ? PixelFormat::BC3_UNORM
                                                                : PixelFormat::BC7_UNORM;
    const size_t block_bytes = mode == AstcRecompression::Bc1 ? 8 : 16;
    const uint32_t blocks_x = Common::DivCeil(width, 4U);
    std::vector<uint8_t> result(size_t{width} * height * 4);
    for (uint32_t y = 0; y < height; y += 4) {
        for (uint32_t x = 0; x < width; x += 4) {
            VideoCommon::BufferImageCopy copy{};
            copy.buffer_row_length = 4;
            copy.image_subresource.num_layers = 1;
            copy.image_extent = {4, 4, 1};
            std::array<uint8_t, 64> texels{};
            VideoCommon::DecompressBCn(
                blocks.subspan((size_t{y / 4} * blocks_x + x / 4) * block_bytes, block_bytes),
                texels, copy, format);
            for (uint32_t row = 0; row < std::min(4U, height - y); ++row) {
                std::memcpy(result.data() + (size_t{y + row} * width + x) * 4,
                            texels.data() + size_t{row} * 16, std::min(4U, width - x) * 4);
            }
        }
    }
    return result;
}

struct Quality {
    double psnr;
    uint32_t alpha_errors; ///< Opaque or fully transparent texels that are not so any more
};

Quality Compare(std::span<const uint8_t> expected, std::span<const uint8_t> got, bool bc1) {
    double squares = 0;
    size_t count = 0;
    uint32_t alpha_errors = 0;
    for (size_t i = 0; i < expected.size(); i += 4) {
        const uint8_t alpha = expected[i + 3];
        const uint8_t wanted = bc1 ? (alpha >= 128 ? 255 : 0) : alpha;
        alpha_errors += (wanted == 0 || wanted == 255) && got[i + 3] != wanted;
        if (bc1 && wanted == 0) {
            continue; // BC1 has no colour for transparent texels
        }
        for (size_t c = 0; c < (bc1 ? 3 : 4); ++c) {
            const double d = static_cast<double>(expected[i + c]) - got[i + c];
            squares += d * d;
        }
        count += bc1 ? 3 : 4;
    }
    const double mse = squares / static_cast<double>(std::max<size_t>(count, 1));
    return {mse == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse), alpha_errors};
}

struct Harness {
    Vulkan::Scheduler& scheduler;
    Vulkan::StagingBufferPool& staging;
    Vulkan::TextureCacheRuntime& runtime;

    void Upload(Vulkan::Image& image, const Texture& texture) {
        const Vulkan::StagingBufferRef map =
            staging.Request(texture.guest.size(), Vulkan::MemoryUsage::Upload);
        std::memcpy(map.mapped_span.data(), texture.guest.data(), texture.guest.size());
        runtime.AccelerateImageUpload(image, map, VideoCommon::FullUploadSwizzles(image.info));
    }

    /// What the texture cache does when the GPU has no memory to compress the texture. Returns the
    /// blocks
    std::vector<uint8_t> UploadFromCpu(Vulkan::Image& image, const Texture& texture) {
        const Vulkan::StagingBufferRef map =
            staging.Request(image.converted_size_bytes, Vulkan::MemoryUsage::Upload);
        std::vector<VideoCommon::BufferImageCopy> copies = texture.copies;
        VideoCommon::ConvertImage(texture.linear, texture.info, map.mapped_span, copies);
        image.UploadMemory(map, copies);
        return {map.mapped_span.begin(), map.mapped_span.begin() + image.converted_size_bytes};
    }

    std::vector<uint8_t> Download(Vulkan::Image& image, size_t block_bytes) {
        boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies;
        size_t total = 0;
        for (int32_t level = 0; level < image.info.resources.levels; ++level) {
            const uint32_t w = std::max(image.info.size.width >> level, 1U);
            const uint32_t h = std::max(image.info.size.height >> level, 1U);
            const uint32_t bx = Common::DivCeil(w, 4U), by = Common::DivCeil(h, 4U);
            const size_t size = size_t{bx} * by * block_bytes * image.info.resources.layers;
            copies.push_back({
                .buffer_offset = total,
                .buffer_size = size,
                .buffer_row_length = bx * 4,
                .buffer_image_height = by * 4,
                .image_subresource{level, 0, image.info.resources.layers},
                .image_offset{},
                .image_extent{w, h, 1},
            });
            total += size;
        }
        const Vulkan::StagingBufferRef map = staging.Request(total, Vulkan::MemoryUsage::Download);
        image.DownloadMemory(map, copies);
        scheduler.Finish();
        return {map.mapped_span.begin(), map.mapped_span.begin() + total};
    }
};

/// Textures of many sizes in one submission, as on a loading screen
void RunManySizes(Harness& harness, const Texture& texture) {
    constexpr uint64_t LIMIT = 256ULL << 20;
    std::vector<Vulkan::Image> images;
    uint64_t largest = 0;
    uint64_t requested = 0;
    for (uint32_t i = 0; i < 24; ++i) {
        VideoCommon::ImageInfo info = texture.info;
        info.size = {2048 - 32 * i, 2048, 1};
        info.resources.levels = 1;
        Vulkan::Image& image = images.emplace_back(harness.runtime, info, 0, 0);
        Check(harness.runtime.CanAccelerateImageUpload(image), "the GPU takes each size");
        const Vulkan::StagingBufferRef map =
            harness.staging.Request(image.guest_size_bytes, Vulkan::MemoryUsage::Upload);
        std::memset(map.mapped_span.data(), 0, image.guest_size_bytes);
        harness.runtime.AccelerateImageUpload(image, map, VideoCommon::FullUploadSwizzles(info));
        uint64_t total = 0;
        for (const Vulkan::TextureCacheRuntime::AstcScratch& scratch :
             harness.runtime.astc_scratches) {
            total += scratch.size;
        }
        requested += harness.runtime.astc_scratches.back().size;
        largest = std::max(largest, total);
    }
    Check(requested > LIMIT && largest <= LIMIT, "the temporary memory stays under its limit");
    harness.scheduler.Finish();
    harness.runtime.ReleaseAstcScratches();
    Check(harness.runtime.astc_scratches.empty(), "idle temporary memory is given back");
}

void RunTexture(Harness& harness, AstcRecompression mode, const Texture& texture,
                const std::string& name, bool print) {
    Vulkan::Image image{harness.runtime, texture.info, 0, 0};
    Check(True(image.flags & VideoCommon::ImageFlagBits::AcceleratedUpload),
          name + ": the GPU takes the texture");
    Check(harness.runtime.CanAccelerateImageUpload(image), name + ": there is memory for it");
    harness.Upload(image, texture);
    const size_t block_bytes = mode == AstcRecompression::Bc1 ? 8 : 16;
    const std::vector<uint8_t> blocks = harness.Download(image, block_bytes);
    Vulkan::Image cpu_image{harness.runtime, texture.info, 0, 0};
    const std::vector<uint8_t> uploaded = harness.UploadFromCpu(cpu_image, texture);
    Check(harness.Download(cpu_image, block_bytes) == uploaded,
          name + ": the image holds the blocks of the CPU");
    size_t offset = 0;
    for (size_t level = 0; level < texture.levels.size(); ++level) {
        const uint32_t w = std::max(texture.info.size.width >> level, 1U);
        const uint32_t h = std::max(texture.info.size.height >> level, 1U);
        const size_t layer_blocks =
            size_t{Common::DivCeil(w, 4U)} * Common::DivCeil(h, 4U) * block_bytes;
        for (int32_t layer = 0; layer < texture.info.resources.layers; ++layer) {
            const std::span<const uint8_t> expected =
                std::span{texture.levels[level]}.subspan(size_t{w} * h * 4 * layer, size_t{w} * h * 4);
            std::vector<uint8_t> cpu_blocks(layer_blocks);
            (mode == AstcRecompression::Bc1   ? Tegra::Texture::BCN::CompressBC1
             : mode == AstcRecompression::Bc3 ? Tegra::Texture::BCN::CompressBC3
                                              : Tegra::Texture::BCN::CompressBC7)(expected, w, h, 1,
                                                                                  cpu_blocks);
            const bool bc1 = mode == AstcRecompression::Bc1;
            const Quality gpu = Compare(
                expected,
                DecodeBlocks(std::span{blocks}.subspan(offset, layer_blocks), w, h, mode), bc1);
            const Quality cpu = Compare(expected, DecodeBlocks(cpu_blocks, w, h, mode), bc1);
            offset += layer_blocks;
            if (print && level == 0 && layer == 0) {
                std::printf("  %-34s gpu %.1f dB, cpu %.1f dB, alpha errors %u and %u\n",
                            name.c_str(), gpu.psnr, cpu.psnr, gpu.alpha_errors, cpu.alpha_errors);
            }
            const std::string where =
                name + " level " + std::to_string(level) + " layer " + std::to_string(layer);
            // The smaller a level, the less its few blocks say about the average
            const double margin = w * h >= 4096 ? 0.5 : w * h >= 256 ? 1.0 : 6.0;
            Check(gpu.psnr >= cpu.psnr - margin || gpu.psnr > 45.0,
                  where + ": quality " + std::to_string(gpu.psnr) + " dB, CPU " +
                      std::to_string(cpu.psnr));
            Check(gpu.alpha_errors == 0, where + ": opaque or transparent texels changed");
            if (mode == AstcRecompression::Bc7) {
                Check(cpu.alpha_errors == 0, where + ": the CPU changed opaque texels");
            }
        }
    }
}

void Bench(Harness& harness, AstcRecompression mode) {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::duration d) {
        return std::chrono::duration<double, std::milli>(d).count();
    };
    const Texture texture =
        MakeTexture(PixelFormat::ASTC_2D_6X6_UNORM, 2048, 2048, 1, 1, Content::CutOut, 3);
    Vulkan::Image image{harness.runtime, texture.info, 0, 0};
    std::vector<double> record, total, cpu;
    const uint32_t tiles = Common::DivCeil(2048U, 6U);
    std::vector<uint8_t> linear(size_t{tiles} * tiles * 16), texels(2048 * 2048 * 4),
        blocks(2048 * 2048);
    for (int run = 0; run < 9; ++run) {
        harness.scheduler.Finish();
        const Clock::time_point start = Clock::now();
        harness.runtime.CanAccelerateImageUpload(image);
        harness.Upload(image, texture);
        record.push_back(ms(Clock::now() - start));
        harness.scheduler.Finish();
        total.push_back(ms(Clock::now() - start));
        const Clock::time_point cpu_start = Clock::now();
        Tegra::Texture::UnswizzleTexture(linear, texture.guest, 16, tiles, tiles, 1, 2, 0);
        Tegra::Texture::ASTC::Decompress(linear, 2048, 2048, 1, 6, 6, texels, false);
        (mode == AstcRecompression::Bc1   ? Tegra::Texture::BCN::CompressBC1
         : mode == AstcRecompression::Bc3 ? Tegra::Texture::BCN::CompressBC3
                                          : Tegra::Texture::BCN::CompressBC7)(texels, 2048, 2048, 1,
                                                                              blocks);
        cpu.push_back(ms(Clock::now() - cpu_start));
    }
    for (std::vector<double>* times : {&record, &total, &cpu}) {
        std::sort(times->begin(), times->end());
    }
    std::printf("%s 2048x2048 6x6: GPU thread %.2f ms (done after %.2f ms), before on the CPU %.2f ms\n",
                Name(mode), record[4], total[4], cpu[4]);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s /path/to/Vulkan/library [bench] [device index]\n", argv[0]);
        return 2;
    }
    const bool bench = argc > 2 && std::string{argv[2]} == "bench";
    const size_t device_index = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 0;
    std::fill(std::begin(Common::Log::g_classLevel), std::end(Common::Log::g_classLevel),
              LogLevel::Critical);
    DynamicLibrary library;
    if (!library.Open(argv[1])) {
        std::fprintf(stderr, "FAIL: Vulkan library opens\n");
        return 1;
    }
    Vulkan::vk::InstanceDispatch dispatch;
#ifdef __APPLE__
    constexpr Core::Frontend::WindowSystemType platform = Core::Frontend::WindowSystemType::Cocoa;
#elif defined(_WIN32)
    constexpr Core::Frontend::WindowSystemType platform = Core::Frontend::WindowSystemType::Windows;
#else
    constexpr Core::Frontend::WindowSystemType platform = Core::Frontend::WindowSystemType::Wayland;
#endif
    Vulkan::vk::Instance instance =
        Vulkan::CreateInstance(library, dispatch, VK_API_VERSION_1_1, platform, !bench);
    VkDebugUtilsMessengerEXT messenger{};
    if (!bench) {
        const VkDebugUtilsMessengerCreateInfoEXT messenger_ci{
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
            .pfnUserCallback = Validation};
        if (dispatch.vkCreateDebugUtilsMessengerEXT(*instance, &messenger_ci, nullptr,
                                                    &messenger) != VK_SUCCESS) {
            std::fprintf(stderr, "FAIL: validation messenger (is the layer installed?)\n");
            return 1;
        }
    }
    const std::vector<VkPhysicalDevice> devices = instance.EnumeratePhysicalDevices();
    if (device_index >= devices.size()) {
        std::fprintf(stderr, "FAIL: no physical device %zu\n", device_index);
        return 1;
    }
    {
        Vulkan::Device device{*instance,
                              Vulkan::vk::PhysicalDevice{devices[device_index], dispatch}, nullptr,
                              dispatch};
        std::printf("device: %s\n", std::string(device.GetModelName()).c_str());
        if (device.IsOptimalAstcSupported()) {
            std::puts("it samples ASTC itself: nothing to test");
            return 0;
        }
        Vulkan::StateTracker state;
        Vulkan::Scheduler scheduler{device, state};
        Vulkan::MemoryAllocator allocator{device};
        Vulkan::StagingBufferPool staging{device, allocator, scheduler};
        Vulkan::DescriptorPool descriptors{device, scheduler};
        Vulkan::ComputePassDescriptorQueue descriptor_queue{device, scheduler};
        Vulkan::BlitImageHelper blitter{device, scheduler, state, descriptors};
        Vulkan::RenderPassCache render_passes{device};
        videoSettings.accelerate_astc = AstcDecodeMode::Gpu;
        for (const AstcRecompression mode :
             {AstcRecompression::Bc1, AstcRecompression::Bc3, AstcRecompression::Bc7}) {
            videoSettings.astc_recompression = mode;
            Vulkan::TextureCacheRuntime runtime{device,      scheduler,     allocator,
                                                staging,     blitter,       render_passes,
                                                descriptors, descriptor_queue};
            Harness harness{scheduler, staging, runtime};
            if (bench) {
                Bench(harness, mode);
                scheduler.Finish();
                continue;
            }
            for (const Content content : {Content::Opaque, Content::CutOut}) {
                // Twice: the second texture uses the temporary image of the first again
                for (uint32_t round = 0; round < 2; ++round) {
                    const std::string suffix =
                        std::string{" "} + Name(mode) +
                        (content == Content::Opaque ? " opaque" : " cut-out");
                    const auto run = [&](const char* name, PixelFormat format, uint32_t w,
                                         uint32_t h, int32_t levels, int32_t layers) {
                        RunTexture(harness, mode,
                                   MakeTexture(format, w, h, levels, layers, content, round * 7 + 1),
                                   name + suffix, round == 0);
                    };
                    run("4x4 256x256", PixelFormat::ASTC_2D_4X4_UNORM, 256, 256, 9, 1);
                    run("5x4 sRGB 203x77", PixelFormat::ASTC_2D_5X4_SRGB, 203, 77, 8, 1);
                    run("8x8 sRGB 128x128 x6", PixelFormat::ASTC_2D_8X8_SRGB, 128, 128, 5, 6);
                    run("12x12 500x300 x3", PixelFormat::ASTC_2D_12X12_UNORM, 500, 300, 1, 3);
                }
            }
            RunManySizes(harness, MakeTexture(PixelFormat::ASTC_2D_4X4_UNORM, 64, 64, 1, 1,
                                              Content::Opaque, 1));
            {
                Vulkan::Image image{
                    runtime, MakeTexture(PixelFormat::ASTC_2D_4X4_UNORM, 64, 64, 1, 1, Content::Opaque, 1).info,
                    0, 0};
                Check(runtime.CanAccelerateImageUpload(image), "there is memory again");
            }
            Check(!runtime.astc_scratches.empty(), "the temporary images are kept");
            Check(allocator.GetLastingMemoryUsage() < device.GetDeviceMemoryUsage(),
                  "their memory is not counted");
            for (int frame = 0; frame < 64; ++frame) {
                scheduler.Finish();
                runtime.TickFrame();
            }
            Check(runtime.astc_scratches.empty(), "unused temporary images are freed");
            scheduler.Finish();
        }
    }
    if (messenger) {
        dispatch.vkDestroyDebugUtilsMessengerEXT(*instance, messenger, nullptr);
    }
    Check(validation_errors == 0, "no validation errors");
    if (failures) {
        std::printf("astc to bcn: %d checks failed\n", failures);
        return 1;
    }
    std::puts(bench ? "done" : "astc to bcn: all checks passed");
    return 0;
}
