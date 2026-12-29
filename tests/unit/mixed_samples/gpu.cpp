// SPDX-License-Identifier: GPL-2.0-or-later
// Manual headless integration test with the Vulkan validation layer: 1x color targets drawn with
// a multisampled depth buffer keep what the draw does not cover, blits and clears have the sample
// count of their target, and quad indices are expanded on the GPU as they are on the CPU.
#include "nxemu-video/video_settings.h"
#include "common/dynamic_library.h"
#include "module_common/log.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/quad_index_table.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/vulkan_common/vulkan_instance.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

using VideoCommon::BufferImageCopy;
using VideoCommon::ImageType;
using VideoCommon::ImageViewType;
using VideoCommon::Region2D;
using VideoCore::Surface::PixelFormat;
using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

int failures = 0;
void Check(bool ok, const std::string& message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
        ++failures;
    }
}

// The commands that raise an error are not submitted yet: the process ends before a GPU runs them
VKAPI_ATTR VkBool32 VKAPI_CALL Validation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                          VkDebugUtilsMessageTypeFlagsEXT,
                                          const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        std::fprintf(stderr, "VALIDATION: %.600s\n", data->pMessage);
        std::_Exit(1);
    }
    return VK_FALSE;
}

struct Gpu {
    explicit Gpu(Vulkan::Device& device_) : device{device_} {}

    Vulkan::Device& device;
    Vulkan::StateTracker state;
    Vulkan::Scheduler scheduler{device, state};
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StagingBufferPool staging{device, allocator, scheduler};
    Vulkan::DescriptorPool descriptors{device, scheduler};
    Vulkan::ComputePassDescriptorQueue descriptor_queue{device, scheduler};
    Vulkan::BlitImageHelper blitter{device, scheduler, state, descriptors};
    Vulkan::RenderPassCache render_passes{device};
    Vulkan::TextureCacheRuntime runtime{device,  scheduler,     allocator,   staging,
                                        blitter, render_passes, descriptors, descriptor_queue};
};

constexpr std::uint32_t WIDTH = 64;
constexpr std::uint32_t HEIGHT = 32;
/// The images have one more level and layer than the targets, which are not the first ones
constexpr std::int32_t LEVEL = 1;
constexpr std::int32_t LAYER = 1;

struct Target {
    Target(Gpu& gpu, PixelFormat format, std::uint32_t samples, std::int32_t layers = 1) {
        VideoCommon::ImageInfo info;
        info.format = format;
        info.type = ImageType::e2D;
        info.num_samples = samples;
        // Samples are a grid of texels
        const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(static_cast<int>(samples));
        level = samples == 1 ? LEVEL : 0;
        layer = samples == 1 ? LAYER : 0;
        info.size = {WIDTH << samples_x << level, HEIGHT << samples_y << level, 1};
        info.resources.levels = level + 1;
        info.resources.layers = layer + layers;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        image = std::make_unique<Vulkan::Image>(gpu.runtime, info, 0, 0);
        const VideoCommon::ImageViewInfo view_info{
            layers > 1 ? ImageViewType::e2DArray : ImageViewType::e2D, format,
            VideoCommon::SubresourceRange{.base{.level = level, .layer = layer},
                                          .extent{.levels = 1, .layers = layers}}};
        view = std::make_unique<Vulkan::ImageView>(gpu.runtime, view_info, VideoCommon::ImageId{},
                                                   *image);
        gpu.runtime.TransitionImageLayout(*image);
    }

    [[nodiscard]] BufferImageCopy Copy(std::int32_t index, std::uint32_t bytes) const {
        return {.buffer_offset = 0,
                .buffer_size = std::size_t{WIDTH} * HEIGHT * bytes,
                .buffer_row_length = WIDTH,
                .buffer_image_height = HEIGHT,
                .image_subresource{.base_level = level, .base_layer = layer + index, .num_layers = 1},
                .image_offset{},
                .image_extent{WIDTH, HEIGHT, 1}};
    }

    void Upload(Gpu& gpu, std::int32_t index, std::span<const std::uint8_t> data) {
        const auto buffer = gpu.staging.Request(data.size(), Vulkan::MemoryUsage::Upload);
        std::ranges::copy(data, buffer.mapped_span.begin());
        const std::array copies{Copy(index, static_cast<std::uint32_t>(data.size() / (WIDTH * HEIGHT)))};
        image->UploadMemory(buffer, copies);
    }

    [[nodiscard]] std::vector<std::uint8_t> Download(Gpu& gpu, std::int32_t index,
                                                     std::uint32_t bytes) {
        const std::size_t size = std::size_t{WIDTH} * HEIGHT * bytes;
        const auto buffer = gpu.staging.Request(size, Vulkan::MemoryUsage::Download);
        const std::array copies{Copy(index, bytes)};
        image->DownloadMemory(buffer, copies);
        gpu.scheduler.Finish();
        return {buffer.mapped_span.begin(), buffer.mapped_span.begin() + size};
    }

    std::int32_t level{};
    std::int32_t layer{};
    std::unique_ptr<Vulkan::Image> image;
    std::unique_ptr<Vulkan::ImageView> view;
};

/// Different in each texel, layer and round, with every value of a byte
std::vector<std::uint8_t> Pattern(std::uint32_t bytes, std::uint32_t seed, bool is_half_float) {
    std::vector<std::uint8_t> data(std::size_t{WIDTH} * HEIGHT * bytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i * 7 + i / 256 * 31 + seed * 57);
        if (is_half_float && i % 2 == 1) {
            // Finite, positive and not denormal
            data[i] = static_cast<std::uint8_t>(0x10 + data[i] % 0x60);
        }
    }
    return data;
}

constexpr Region2D CLEARED{{8, 4}, {24, 20}};

void TestMixedSamples(Gpu& gpu) {
    struct Case {
        PixelFormat format;
        std::uint32_t bytes;
        const char* name;
        bool is_integer;
        bool is_half_float;
    };
    for (const Case& test : {Case{PixelFormat::A8B8G8R8_UNORM, 4, "RGBA8", false, false},
                             Case{PixelFormat::A8B8G8R8_SRGB, 4, "RGBA8 sRGB", false, false},
                             Case{PixelFormat::R16G16B16A16_FLOAT, 8, "RGBA16F", false, true},
                             Case{PixelFormat::R32_UINT, 4, "R32UI", true, false},
                             Case{PixelFormat::R32_SINT, 4, "R32I", true, false}}) {
        for (const std::int32_t layers : {1, 2}) {
            const std::string name = std::string{test.name} + ", layers " + std::to_string(layers);
            Target color{gpu, test.format, 1, layers};
            Target depth{gpu, PixelFormat::D32_FLOAT, 4, layers};
            Vulkan::Framebuffer framebuffer{gpu.runtime, color.view.get(), depth.view.get(),
                                            VkExtent2D{WIDTH, HEIGHT}, false};
            Check(framebuffer.Samples() == VK_SAMPLE_COUNT_4_BIT, name + ": the passes have 4 samples");
            // The second round finds other contents, which no pass of the framebuffer drew
            for (std::uint32_t round = 0; round < 2; ++round) {
                std::vector<std::vector<std::uint8_t>> expected;
                for (std::int32_t layer = 0; layer < layers; ++layer) {
                    expected.push_back(Pattern(test.bytes, round * 2 + layer, test.is_half_float));
                    color.Upload(gpu, layer, expected.back());
                }
                if (test.is_integer) {
                    // A pass that draws nothing
                    gpu.scheduler.RequestRenderpass(&framebuffer);
                    gpu.scheduler.Record([](Vulkan::vk::CommandBuffer) {});
                } else {
                    gpu.blitter.ClearColor(&framebuffer, 0xF, {1.0f, 0.0f, 1.0f, 1.0f}, CLEARED);
                    const std::array<std::uint8_t, 4> bytes{255, 0, 255, 255};
                    const std::array<std::uint16_t, 4> halves{0x3C00, 0, 0x3C00, 0x3C00};
                    for (std::int32_t y = CLEARED.start.y; y < CLEARED.end.y; ++y) {
                        for (std::int32_t x = CLEARED.start.x; x < CLEARED.end.x; ++x) {
                            std::memcpy(expected[0].data() + (y * WIDTH + x) * test.bytes,
                                        test.is_half_float ? static_cast<const void*>(halves.data())
                                                           : bytes.data(),
                                        test.bytes);
                        }
                    }
                }
                gpu.scheduler.RequestOutsideRenderPassOperationContext();
                for (std::int32_t layer = 0; layer < layers; ++layer) {
                    Check(color.Download(gpu, layer, test.bytes) == expected[layer],
                          name + ", round " + std::to_string(round) + ", layer " +
                              std::to_string(layer) + ": texels the draw does not cover are kept");
                }
            }
            gpu.scheduler.Finish();
        }
    }
}

/// Two depth buffers with other sample counts and sizes draw to one target in turns
void TestSharedTarget(Gpu& gpu) {
    Target color{gpu, PixelFormat::A8B8G8R8_UNORM, 1};
    Target depth_4{gpu, PixelFormat::D32_FLOAT, 4};
    Target depth_2{gpu, PixelFormat::D32_FLOAT, 2};
    Vulkan::Framebuffer first{gpu.runtime, color.view.get(), depth_4.view.get(),
                              VkExtent2D{WIDTH / 2, HEIGHT / 2}, false};
    Vulkan::Framebuffer second{gpu.runtime, color.view.get(), depth_2.view.get(),
                               VkExtent2D{WIDTH / 2, HEIGHT}, false};
    Vulkan::Framebuffer third{gpu.runtime, color.view.get(), depth_4.view.get(),
                              VkExtent2D{WIDTH / 2, HEIGHT}, false};
    const std::vector<std::uint8_t> expected = Pattern(4, 9, false);
    color.Upload(gpu, 0, expected);
    for (Vulkan::Framebuffer* const framebuffer : {&first, &second, &third, &first}) {
        gpu.scheduler.RequestRenderpass(framebuffer);
        gpu.scheduler.Record([](Vulkan::vk::CommandBuffer) {});
    }
    gpu.scheduler.RequestOutsideRenderPassOperationContext();
    Check(color.Download(gpu, 0, 4) == expected, "framebuffers of one target keep its contents");
}

void TestSampleCounts(Gpu& gpu) {
    using VideoCommon::IR::BlitFilter;
    using VideoCommon::IR::BlitOperation;
    const VkExtent2D extent{WIDTH, HEIGHT};
    const Region2D all{{0, 0}, {WIDTH, HEIGHT}};
    Target source{gpu, PixelFormat::A8B8G8R8_UNORM, 1};
    Target source_depth{gpu, PixelFormat::S8_UINT_D24_UNORM, 1};
    source.Upload(gpu, 0, Pattern(4, 3, false));
    source_depth.Upload(gpu, 0, Pattern(4, 4, false));
    const VkImageView source_view = source.view->Handle(Shader::TextureType::Color2D);
    for (const std::uint32_t samples : {1U, 2U, 4U}) {
        Target color{gpu, PixelFormat::A8B8G8R8_UNORM, samples};
        Target depth{gpu, PixelFormat::S8_UINT_D24_UNORM, samples};
        Vulkan::Framebuffer draws_color{gpu.runtime, color.view.get(), nullptr, extent, false};
        Vulkan::Framebuffer draws_depth{gpu.runtime, nullptr, depth.view.get(), extent, false};
        gpu.blitter.BlitColor(&draws_color, source_view, all, all, BlitFilter::Point,
                              BlitOperation::SrcCopy);
        const auto sampler = gpu.device.GetLogical().CreateSampler({
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .maxLod = 0.0f,
        });
        gpu.blitter.BlitColor(&draws_color, source_view, source.view->ImageHandle(), *sampler, all,
                              all, {WIDTH, HEIGHT, 1});
        gpu.blitter.ClearColor(&draws_color, 0x5, {1.0f, 0.0f, 1.0f, 1.0f}, CLEARED);
        gpu.blitter.ClearDepthStencil(&draws_depth, true, 0.5f, 0x0F, 3, 0, CLEARED);
        gpu.blitter.BlitDepthStencil(&draws_depth, source_depth.view->DepthView(),
                                     source_depth.view->StencilView(), all, all, BlitFilter::Point,
                                     BlitOperation::SrcCopy);
        gpu.scheduler.RequestOutsideRenderPassOperationContext();
        gpu.scheduler.Finish();
        std::printf("blits and clears to a target of %u samples: valid\n", samples);
    }
}

template <typename T>
void TestQuads(Gpu& gpu, Vulkan::QuadIndexedPass& pass, IndexFormat format) {
    constexpr std::uint32_t COUNT = 4100;
    for (const std::uint32_t first : {0U, 1U, 2U, 3U, 7U}) {
        std::vector<T> indices(first + COUNT);
        for (std::size_t i = 0; i < indices.size(); ++i) {
            indices[i] = static_cast<T>(i * 40503 + 11);
        }
        const std::size_t size = indices.size() * sizeof(T);
        const auto source = gpu.staging.Request(size, Vulkan::MemoryUsage::Upload);
        std::memcpy(source.mapped_span.data(), indices.data(), size);
        for (const bool is_strip : {false, true}) {
            for (const bool last : {false, true}) {
                const std::uint32_t quads = Vulkan::QuadCount(COUNT, is_strip);
                std::vector<std::uint32_t> expected(quads * 6);
                VideoCommon::ExpandGuestIndices(
                    is_strip ? VideoCommon::IndexExpansion::QuadStrip : VideoCommon::IndexExpansion::Quads,
                    last, reinterpret_cast<const std::uint8_t*>(indices.data() + first), sizeof(T),
                    COUNT, 0, expected.data());
                const auto [buffer, offset] = pass.Assemble(
                    format, COUNT, first, source.buffer, static_cast<std::uint32_t>(source.offset),
                    static_cast<std::uint32_t>(size), is_strip, last);
                const std::size_t bytes = expected.size() * sizeof(std::uint32_t);
                const auto result = gpu.staging.Request(bytes, Vulkan::MemoryUsage::Download);
                const VkBufferCopy copy{offset, result.offset, bytes};
                gpu.scheduler.RequestOutsideRenderPassOperationContext();
                gpu.scheduler.Record([source_buffer = buffer, destination = result.buffer,
                                      copy](Vulkan::vk::CommandBuffer cmdbuf) {
                    constexpr VkMemoryBarrier barrier{
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    };
                    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
                    cmdbuf.CopyBuffer(source_buffer, destination, copy);
                });
                gpu.scheduler.Finish();
                Check(std::memcmp(result.mapped_span.data(), expected.data(), bytes) == 0,
                      std::to_string(sizeof(T) * 8) + "-bit quad indices, first " +
                          std::to_string(first) + (is_strip ? ", strip" : ", list") +
                          (last ? ", last" : ", first"));
            }
        }
    }
}

void TestDepthClip(Gpu& gpu) {
    std::printf("depth clip and clamp set apart: %d\n", gpu.device.SupportsDynamicDepthClip());
    if (!gpu.device.SupportsDynamicDepthClip()) {
        return;
    }
    gpu.scheduler.RequestOutsideRenderPassOperationContext();
    gpu.scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.SetDepthClampEnableEXT(true);
        cmdbuf.SetDepthClipEnableEXT(true);
    });
    gpu.scheduler.Finish();
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "Usage: %s /path/to/Vulkan/library\n", argv[0]);
        return 2;
    }
    std::fill(std::begin(Common::Log::g_classLevel), std::end(Common::Log::g_classLevel),
              LogLevel::Critical);
    DynamicLibrary library;
    if (!library.Open(argv[1])) {
        std::fprintf(stderr, "FAIL: Vulkan library opens\n");
        return 1;
    }
    Vulkan::vk::InstanceDispatch dispatch;
#ifdef __APPLE__
    constexpr auto platform = Core::Frontend::WindowSystemType::Cocoa;
#elif defined(_WIN32)
    constexpr auto platform = Core::Frontend::WindowSystemType::Windows;
#else
    constexpr auto platform = Core::Frontend::WindowSystemType::Wayland;
#endif
    auto instance = Vulkan::CreateInstance(library, dispatch, VK_API_VERSION_1_1, platform, true);
    VkDebugUtilsMessengerEXT messenger{};
    const VkDebugUtilsMessengerCreateInfoEXT messenger_ci{
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
        .pfnUserCallback = Validation};
    if (dispatch.vkCreateDebugUtilsMessengerEXT(*instance, &messenger_ci, nullptr, &messenger) !=
        VK_SUCCESS) {
        std::fprintf(stderr, "FAIL: validation messenger (is the validation layer installed?)\n");
        return 1;
    }
    const auto devices = instance.EnumeratePhysicalDevices();
    if (devices.empty()) {
        std::fprintf(stderr, "FAIL: no physical device\n");
        return 1;
    }
    {
        Vulkan::Device device{*instance, Vulkan::vk::PhysicalDevice{devices[0], dispatch}, nullptr,
                              dispatch};
        std::printf("device: %s\n", std::string(device.GetModelName()).c_str());
        Gpu gpu{device};
        TestDepthClip(gpu);
        TestMixedSamples(gpu);
        TestSharedTarget(gpu);
        TestSampleCounts(gpu);
        Vulkan::QuadIndexedPass quads{device, gpu.scheduler, gpu.descriptors, gpu.staging,
                                      gpu.descriptor_queue};
        TestQuads<std::uint8_t>(gpu, quads, IndexFormat::UnsignedByte);
        TestQuads<std::uint16_t>(gpu, quads, IndexFormat::UnsignedShort);
        TestQuads<std::uint32_t>(gpu, quads, IndexFormat::UnsignedInt);
        gpu.scheduler.Finish();
    }
    dispatch.vkDestroyDebugUtilsMessengerEXT(*instance, messenger, nullptr);
    if (failures) {
        std::printf("mixed samples: %d checks failed\n", failures);
        return 1;
    }
    std::puts("mixed samples: all checks passed");
    return 0;
}
