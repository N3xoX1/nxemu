// SPDX-License-Identifier: GPL-2.0-or-later
// Headless Metal test: 1x color targets drawn with a multisampled depth buffer keep what the
// draws do not cover, also when something else wrote them since the last pass.
#include "nxemu-video/video_settings.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/renderer_metal/mtl_blit_image.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/texture_cache/util.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

using VideoCommon::BufferImageCopy;
using VideoCommon::ImageViewType;
using VideoCore::Surface::PixelFormat;

int failures = 0;
void Check(bool ok, const std::string& message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
        ++failures;
    }
}

struct Gpu {
    Metal::Device device{0};
    Metal::Scheduler scheduler{device};
    Metal::MemoryAllocator allocator{device};
    Metal::StagingBufferPool staging{device, allocator, scheduler};
    Metal::BlitImageHelper blitter{device, scheduler};
    Metal::TextureCacheRuntime runtime{device, scheduler, allocator, staging, blitter};
};

constexpr std::uint32_t WIDTH = 64;
constexpr std::uint32_t HEIGHT = 32;

std::shared_ptr<Metal::Image> MakeImage(Gpu& gpu, PixelFormat format, std::uint32_t samples,
                                        std::int32_t levels, std::int32_t layers) {
    VideoCommon::ImageInfo info{};
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.num_samples = samples;
    // Samples are a grid of texels
    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(static_cast<int>(samples));
    info.size = {(WIDTH << samples_x) << (levels - 1), (HEIGHT << samples_y) << (levels - 1), 1};
    info.resources.levels = levels;
    info.resources.layers = layers;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    return std::make_shared<Metal::Image>(gpu.runtime, info, 0, 0);
}

/// Some layers of one level of an image
struct Target {
    Target(Gpu& gpu, std::shared_ptr<Metal::Image> image_, PixelFormat format,
           std::int32_t level_ = 0, std::int32_t layer_ = 0, std::int32_t layers = 1)
        : image{std::move(image_)}, level{level_}, layer{layer_} {
        const VideoCommon::ImageViewInfo view_info{
            layers > 1 ? ImageViewType::e2DArray : ImageViewType::e2D, format,
            VideoCommon::SubresourceRange{.base{.level = level, .layer = layer},
                                          .extent{.levels = 1, .layers = layers}}};
        view = std::make_unique<Metal::ImageView>(gpu.runtime, view_info, VideoCommon::ImageId{},
                                                  *image);
        width = std::max(1u, image->info.size.width >> level);
        height = std::max(1u, image->info.size.height >> level);
    }

    [[nodiscard]] BufferImageCopy Copy(std::int32_t index, std::uint32_t bytes) const {
        return {.buffer_offset = 0,
                .buffer_size = std::size_t{width} * height * bytes,
                .buffer_row_length = width,
                .buffer_image_height = height,
                .image_subresource{.base_level = level, .base_layer = layer + index, .num_layers = 1},
                .image_offset{},
                .image_extent{width, height, 1}};
    }

    void Upload(Gpu& gpu, std::int32_t index, std::span<const std::uint8_t> data) {
        const auto buffer = gpu.runtime.UploadStagingBuffer(data.size());
        std::ranges::copy(data, buffer.mapped_span.begin());
        const std::array copies{
            Copy(index, static_cast<std::uint32_t>(data.size() / (std::size_t{width} * height)))};
        image->UploadMemory(buffer, copies);
    }

    [[nodiscard]] std::vector<std::uint8_t> Download(Gpu& gpu, std::int32_t index,
                                                     std::uint32_t bytes) {
        const std::size_t size = std::size_t{width} * height * bytes;
        const auto buffer = gpu.runtime.DownloadStagingBuffer(size);
        const std::array copies{Copy(index, bytes)};
        image->DownloadMemory(buffer, copies);
        gpu.runtime.Finish();
        return {buffer.mapped_span.begin(), buffer.mapped_span.begin() + size};
    }

    std::shared_ptr<Metal::Image> image;
    std::int32_t level;
    std::int32_t layer;
    std::uint32_t width;
    std::uint32_t height;
    std::unique_ptr<Metal::ImageView> view;
};

/// Different in each texel, layer and round
std::vector<std::uint8_t> Pattern(std::size_t size, std::uint32_t seed, bool is_half_float) {
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i * 7 + i / 256 * 31 + seed * 57);
        if (is_half_float && i % 2 == 1) {
            // Finite, positive and not denormal
            data[i] = static_cast<std::uint8_t>(0x10 + data[i] % 0x60);
        }
    }
    return data;
}

struct Rect {
    std::int32_t left, top, right, bottom;
};
constexpr Rect CLEARED{8, 4, 24, 20};

void OpenPass(Gpu& gpu, const Metal::RenderPassState& pass) {
    gpu.scheduler.RequestRenderPass(pass);
}

void ClearPart(Gpu& gpu, const Metal::RenderPassState& pass) {
    constexpr std::array<std::uint32_t, 4> color{std::bit_cast<std::uint32_t>(1.0f), 0,
                                                 std::bit_cast<std::uint32_t>(1.0f),
                                                 std::bit_cast<std::uint32_t>(1.0f)};
    gpu.blitter.ClearAttachments(pass, 0, true, false, false, color, 1.0f, 0, CLEARED.left,
                                 CLEARED.top, CLEARED.right, CLEARED.bottom);
}

void TestContents(Gpu& gpu) {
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
            // The target is neither the first level nor the first layer
            Target color{gpu, MakeImage(gpu, test.format, 1, 2, layers + 1), test.format, 1, 1,
                         layers};
            Target depth{gpu, MakeImage(gpu, PixelFormat::D32_FLOAT, 4, 1, layers),
                         PixelFormat::D32_FLOAT, 0, 0, layers};
            const Metal::Framebuffer framebuffer{gpu.runtime, color.view.get(), depth.view.get(),
                                                 WIDTH, HEIGHT, false};
            const Metal::RenderPassState& pass = framebuffer.GetRenderPassState();
            Check(pass.sample_count == 4 && pass.color[0].resolve_texture != nullptr,
                  name + ": the passes have 4 samples");
            // The second round finds other contents, which no pass of the framebuffer drew
            for (std::uint32_t round = 0; round < 2; ++round) {
                std::vector<std::vector<std::uint8_t>> expected;
                for (std::int32_t layer = 0; layer < layers; ++layer) {
                    expected.push_back(Pattern(std::size_t{WIDTH} * HEIGHT * test.bytes,
                                               round * 2 + layer, test.is_half_float));
                    color.Upload(gpu, layer, expected.back());
                }
                OpenPass(gpu, pass);
                // The drawn clear is only for one layer
                if (layers == 1) {
                    ClearPart(gpu, pass);
                    const std::array<std::uint8_t, 4> bytes{255, 0, 255, 255};
                    const std::array<std::uint16_t, 4> halves{0x3C00, 0, 0x3C00, 0x3C00};
                    // Integer clears take the bits of the color
                    const std::uint32_t integer = std::bit_cast<std::uint32_t>(1.0f);
                    const void* const drawn = test.is_integer      ? static_cast<const void*>(&integer)
                                              : test.is_half_float ? halves.data()
                                                                   : static_cast<const void*>(bytes.data());
                    for (std::int32_t y = CLEARED.top; y < CLEARED.bottom; ++y) {
                        for (std::int32_t x = CLEARED.left; x < CLEARED.right; ++x) {
                            std::memcpy(expected[0].data() + (y * WIDTH + x) * test.bytes, drawn,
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

/// Framebuffers of two levels of one image, the first one used again after the second is made
void TestLevels(Gpu& gpu) {
    constexpr PixelFormat FORMAT = PixelFormat::A8B8G8R8_UNORM;
    const auto image = MakeImage(gpu, FORMAT, 1, 2, 1);
    const auto small_depth = MakeImage(gpu, PixelFormat::D32_FLOAT, 4, 1, 1);
    const auto large_depth = MakeImage(gpu, PixelFormat::D32_FLOAT, 4, 2, 1);
    Target small{gpu, image, FORMAT, 1};
    Target large{gpu, image, FORMAT, 0};
    Target small_z{gpu, small_depth, PixelFormat::D32_FLOAT};
    Target large_z{gpu, large_depth, PixelFormat::D32_FLOAT};
    const Metal::Framebuffer first{gpu.runtime, small.view.get(), small_z.view.get(),
                                   small.width, small.height, false};
    const Metal::Framebuffer second{gpu.runtime, large.view.get(), large_z.view.get(),
                                    large.width, large.height, false};
    for (const Metal::Framebuffer* const framebuffer : {&first, &second}) {
        const Metal::ColorAttachment& color = framebuffer->GetRenderPassState().color[0];
        Check(color.resolve_texture != nullptr &&
                  color.texture->width() == color.resolve_texture->width() &&
                  color.texture->height() == color.resolve_texture->height(),
              "a target resolves from a texture of its size");
    }
    const auto small_data = Pattern(std::size_t{small.width} * small.height * 4, 3, false);
    const auto large_data = Pattern(std::size_t{large.width} * large.height * 4, 5, false);
    small.Upload(gpu, 0, small_data);
    large.Upload(gpu, 0, large_data);
    for (const Metal::Framebuffer* const framebuffer : {&first, &second, &first}) {
        OpenPass(gpu, framebuffer->GetRenderPassState());
        gpu.scheduler.RequestOutsideRenderPassOperationContext();
        gpu.scheduler.Finish();
    }
    Check(small.Download(gpu, 0, 4) == small_data, "the small level is kept");
    Check(large.Download(gpu, 0, 4) == large_data, "the large level is kept");
}

/// Targets of different kinds in one pass: each is loaded from its own
void TestSeveralTargets(Gpu& gpu) {
    constexpr std::array FORMATS{PixelFormat::A8B8G8R8_UNORM, PixelFormat::R32_UINT,
                                 PixelFormat::R32_SINT, PixelFormat::A8B8G8R8_UNORM};
    std::vector<std::unique_ptr<Target>> targets;
    std::array<Metal::ImageView*, VideoCommon::NUM_RT> views{};
    std::vector<std::vector<std::uint8_t>> expected;
    for (std::size_t i = 0; i < FORMATS.size(); ++i) {
        // Slot 2 stays empty
        const std::size_t slot = i < 2 ? i : i + 1;
        targets.push_back(
            std::make_unique<Target>(gpu, MakeImage(gpu, FORMATS[i], 1, 1, 1), FORMATS[i]));
        views[slot] = targets.back()->view.get();
        expected.push_back(Pattern(std::size_t{WIDTH} * HEIGHT * 4,
                                   static_cast<std::uint32_t>(i) + 11, false));
        targets.back()->Upload(gpu, 0, expected.back());
    }
    Target depth{gpu, MakeImage(gpu, PixelFormat::D32_FLOAT, 4, 1, 1), PixelFormat::D32_FLOAT};
    VideoCommon::RenderTargets key{};
    key.size = {WIDTH, HEIGHT};
    const Metal::Framebuffer framebuffer{gpu.runtime, views, depth.view.get(), key};
    for (int round = 0; round < 2; ++round) {
        OpenPass(gpu, framebuffer.GetRenderPassState());
        gpu.scheduler.RequestOutsideRenderPassOperationContext();
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        Check(targets[i]->Download(gpu, 0, 4) == expected[i],
              "target " + std::to_string(i) + " of several is kept");
    }
}

/// One slice of a volume. The other slices are not touched.
void TestVolume(Gpu& gpu) {
    constexpr PixelFormat FORMAT = PixelFormat::A8B8G8R8_UNORM;
    constexpr std::int32_t DEPTH = 4;
    VideoCommon::ImageInfo info{};
    info.format = FORMAT;
    info.type = VideoCommon::ImageType::e3D;
    info.num_samples = 1;
    info.size = {WIDTH, HEIGHT, DEPTH};
    info.resources.levels = 1;
    info.resources.layers = 1;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    const auto volume = std::make_shared<Metal::Image>(gpu.runtime, info, 0, 0);
    const std::size_t slice_size = std::size_t{WIDTH} * HEIGHT * 4;
    const std::array copies{BufferImageCopy{
        .buffer_offset = 0,
        .buffer_size = slice_size * DEPTH,
        .buffer_row_length = WIDTH,
        .buffer_image_height = HEIGHT,
        .image_subresource{.base_level = 0, .base_layer = 0, .num_layers = 1},
        .image_offset{},
        .image_extent{WIDTH, HEIGHT, DEPTH}}};
    const auto data = Pattern(slice_size * DEPTH, 21, false);
    const auto upload = gpu.runtime.UploadStagingBuffer(data.size());
    std::ranges::copy(data, upload.mapped_span.begin());
    volume->UploadMemory(upload, copies);

    Target depth{gpu, MakeImage(gpu, PixelFormat::D32_FLOAT, 4, 1, 1), PixelFormat::D32_FLOAT};
    for (const std::int32_t slice : {0, 2}) {
        Target color{gpu, volume, FORMAT, 0, slice};
        const Metal::Framebuffer framebuffer{gpu.runtime, color.view.get(), depth.view.get(),
                                             WIDTH, HEIGHT, false};
        Check(framebuffer.GetRenderPassState().color[0].resolve_texture != nullptr,
              "a slice is drawn with 4 samples");
        OpenPass(gpu, framebuffer.GetRenderPassState());
        gpu.scheduler.RequestOutsideRenderPassOperationContext();
        gpu.scheduler.Finish();
    }
    const auto download = gpu.runtime.DownloadStagingBuffer(data.size());
    volume->DownloadMemory(download, copies);
    gpu.runtime.Finish();
    Check(std::ranges::equal(download.mapped_span.first(data.size()), data),
          "the slices of a volume are kept");
}

/// What the draws add to a pass: no other pass, and nothing when the attachment is cleared
void TestPassCount(Gpu& gpu) {
    constexpr PixelFormat FORMAT = PixelFormat::A8B8G8R8_UNORM;
    Target color{gpu, MakeImage(gpu, FORMAT, 1, 1, 1), FORMAT};
    Target depth{gpu, MakeImage(gpu, PixelFormat::D32_FLOAT, 4, 1, 1), PixelFormat::D32_FLOAT};
    const Metal::Framebuffer mixed{gpu.runtime, color.view.get(), depth.view.get(),
                                   WIDTH, HEIGHT, false};
    const Metal::Framebuffer plain{gpu.runtime, color.view.get(), nullptr, WIDTH, HEIGHT, false};
    Check(!plain.GetRenderPassState().HasMixedSamples(),
          "a pass of one sample count has no draw to add");
    color.Upload(gpu, 0, Pattern(std::size_t{WIDTH} * HEIGHT * 4, 31, false));

    const std::uint64_t serial = gpu.scheduler.PassSerial();
    OpenPass(gpu, mixed.GetRenderPassState());
    OpenPass(gpu, mixed.GetRenderPassState());
    Check(gpu.scheduler.PassSerial() - serial == 1, "the target is loaded in the pass itself");
    gpu.scheduler.RequestOutsideRenderPassOperationContext();

    Metal::RenderPassState cleared = mixed.GetRenderPassState();
    cleared.color[0].load_action = Metal::LoadAction::Clear;
    cleared.color[0].clear_color = {1.0, 0.0, 1.0, 1.0};
    OpenPass(gpu, cleared);
    gpu.scheduler.RequestOutsideRenderPassOperationContext();
    const auto texels = color.Download(gpu, 0, 4);
    const std::array<std::uint8_t, 4> expected{255, 0, 255, 255};
    bool all_cleared = true;
    for (std::size_t i = 0; i < texels.size(); ++i) {
        all_cleared &= texels[i] == expected[i % 4];
    }
    Check(all_cleared, "a cleared target is not loaded");
    gpu.scheduler.Finish();
}

} // namespace

int main() {
    std::fill(std::begin(Common::Log::g_classLevel), std::end(Common::Log::g_classLevel),
              LogLevel::Warning);
    if (!Metal::IsMetal4Supported()) {
        std::printf("SKIP: Metal 4 unavailable on this host\n");
        return EXIT_SUCCESS;
    }
    Gpu gpu;
    TestContents(gpu);
    TestLevels(gpu);
    TestSeveralTargets(gpu);
    TestVolume(gpu);
    TestPassCount(gpu);
    gpu.scheduler.Finish();
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::printf("Metal mixed samples: all checks passed\n");
    return EXIT_SUCCESS;
}
