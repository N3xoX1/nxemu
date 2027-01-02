// SPDX-License-Identifier: GPL-2.0-or-later
// Manual headless integration test with the Vulkan validation layer: every image's own format is
// in its view format list, and transcoded sRGB images and their views are valid, for each ASTC
// recompression mode. A color image made for its own format and sRGB twin only keeps its contents
// when it moves to storage with the full list, and can then be viewed in any of its formats.
#include "module_common/log.h"
#include "nxemu-video/video_settings.h"
#include "common/dynamic_library.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/swapchain_formats.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/vulkan_common/vulkan_instance.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

IModuleSettings* g_settings{};
IModuleNotification* g_notify{};

namespace {

using VideoCore::Surface::PixelFormat;

int failures = 0;
void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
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

void CheckSwapchainFormats() {
    using Vulkan::SwapchainImageViewFormat;
    using Vulkan::SwapchainViewFormats;
    for (const VkFormat format : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
                                  VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB}) {
        const auto list = SwapchainViewFormats(format);
        Check(list[0] == format, "swapchain list starts with the image format");
        Check(list[1] != VK_FORMAT_UNDEFINED && list[1] != format,
              "swapchain list has the other encoding");
        const bool bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
        const bool other_bgra =
            list[1] == VK_FORMAT_B8G8R8A8_UNORM || list[1] == VK_FORMAT_B8G8R8A8_SRGB;
        Check(bgra == other_bgra, "swapchain list keeps the channel order");
        Check(SwapchainImageViewFormat(format) ==
                  (bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM),
              "swapchain view is the UNORM format of the image's channel order");
    }
    for (const VkFormat format :
         {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT}) {
        Check(SwapchainViewFormats(format)[1] == VK_FORMAT_UNDEFINED,
              "a format without an sRGB twin makes no mutable list");
        Check(SwapchainImageViewFormat(format) == format, "its view is the image format");
    }
}

constexpr int32_t LIMITED_LEVELS = 2;
constexpr int32_t LIMITED_LAYERS = 2;
constexpr uint32_t LIMITED_SIZE = 64;

// Each subresource holds one color, so scaling keeps it exact
std::vector<VideoCommon::BufferImageCopy> LimitedImageCopies() {
    std::vector<VideoCommon::BufferImageCopy> copies;
    size_t offset = 0;
    for (int32_t level = 0; level < LIMITED_LEVELS; ++level) {
        const uint32_t size = LIMITED_SIZE >> level;
        for (int32_t layer = 0; layer < LIMITED_LAYERS; ++layer) {
            copies.push_back({
                .buffer_offset = offset,
                .buffer_size = size * size * sizeof(uint32_t),
                .buffer_row_length = size,
                .buffer_image_height = size,
                .image_subresource = {.base_level = level, .base_layer = layer, .num_layers = 1},
                .image_offset = {},
                .image_extent = {size, size, 1},
            });
            offset += copies.back().buffer_size;
        }
    }
    return copies;
}

Vulkan::ImageView MakeView(Vulkan::TextureCacheRuntime& runtime, Vulkan::Image& image,
                           PixelFormat format) {
    const VideoCommon::ImageViewInfo info{VideoCommon::ImageViewType::e2D, format};
    return Vulkan::ImageView{runtime, info, VideoCommon::ImageId{}, image};
}

void UploadPixels(Vulkan::TextureCacheRuntime& runtime, Vulkan::Image& image,
                  std::span<const uint32_t> pixels,
                  std::span<const VideoCommon::BufferImageCopy> copies) {
    const Vulkan::StagingBufferRef staging = runtime.UploadStagingBuffer(pixels.size_bytes());
    std::memcpy(staging.mapped_span.data(), pixels.data(), pixels.size_bytes());
    image.UploadMemory(staging, copies);
}

void CheckLimitedViewFormats(Vulkan::TextureCacheRuntime& runtime, Vulkan::Scheduler& scheduler,
                             bool upload, bool scale) {
    constexpr PixelFormat format = PixelFormat::A8B8G8R8_UNORM;
    // As the constructor does on a driver that needs it
    runtime.limits_view_formats = true;
    runtime.compressed_view_formats[static_cast<size_t>(format)] = {
        VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32};

    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {LIMITED_SIZE, LIMITED_SIZE, 1};
    info.resources = {.levels = LIMITED_LEVELS, .layers = LIMITED_LAYERS};
    info.layer_stride = 0x10000;
    Vulkan::Image image{runtime, info, 0, 0};
    Check(runtime.CanView(image.info, format) &&
              runtime.CanView(image.info, PixelFormat::A8B8G8R8_SRGB) &&
              !runtime.CanView(image.info, PixelFormat::R32_UINT) &&
              !runtime.CanView(image.info, PixelFormat::B8G8R8A8_UNORM),
          "a new image takes views in its own format and sRGB twin");

    const std::vector<VideoCommon::BufferImageCopy> copies = LimitedImageCopies();
    const size_t bytes = copies.back().buffer_offset + copies.back().buffer_size;
    std::vector<uint32_t> expected;
    for (size_t index = 0; index < copies.size(); ++index) {
        expected.insert(expected.end(), copies[index].buffer_size / sizeof(uint32_t),
                        0x20406080U + static_cast<uint32_t>(index) * 0x11111111U);
    }
    if (upload) {
        UploadPixels(runtime, image, expected, copies);
    }
    if (scale) {
        Check(image.ScaleUp(), "the image is scaled up");
    }
    const Vulkan::ImageView twin = MakeView(runtime, image, PixelFormat::A8B8G8R8_SRGB);
    const Vulkan::Image old_storage = image.AllowAllViewFormats();
    Check(image.Handle() != old_storage.Handle() && image.IsRescaled() == scale,
          "the image has new storage at the same scale");
    Check(runtime.CanView(image.info, PixelFormat::R32_UINT), "it takes any compatible view");
    const Vulkan::ImageView views[]{MakeView(runtime, image, format),
                                    MakeView(runtime, image, PixelFormat::R32_UINT),
                                    MakeView(runtime, image, PixelFormat::B8G8R8A8_UNORM)};
    if (scale) {
        Check(image.ScaleDown(), "the image is scaled down");
    }
    if (!upload) {
        UploadPixels(runtime, image, expected, copies);
    }
    const Vulkan::StagingBufferRef readback = runtime.DownloadStagingBuffer(bytes);
    image.DownloadMemory(readback, copies);
    scheduler.Finish();
    Check(std::memcmp(readback.mapped_span.data(), expected.data(), bytes) == 0,
          "every level and layer keeps its contents");
}

} // namespace

int main(int argc, char** argv) {
    CheckSwapchainFormats();
    if (argc != 2) {
        std::fprintf(stderr, "Usage: %s /path/to/Vulkan/library\n", argv[0]);
        return failures ? 1 : 2;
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
        std::printf("device: %s, native ASTC %d, native BCn %d\n",
                    std::string(device.GetModelName()).c_str(), device.IsOptimalAstcSupported(),
                    device.IsOptimalBcnSupported());
        Vulkan::StateTracker state;
        Vulkan::Scheduler scheduler{device, state};
        Vulkan::MemoryAllocator allocator{device};
        Vulkan::StagingBufferPool staging{device, allocator, scheduler};
        Vulkan::DescriptorPool descriptors{device, scheduler};
        Vulkan::ComputePassDescriptorQueue descriptor_queue{device, scheduler};
        Vulkan::BlitImageHelper blitter{device, scheduler, state, descriptors};
        Vulkan::RenderPassCache render_passes{device};
        for (const AstcRecompression mode :
             {AstcRecompression::Uncompressed, AstcRecompression::Bc1, AstcRecompression::Bc3,
              AstcRecompression::Bc7}) {
            videoSettings.astc_recompression = mode;
            const unsigned errors_before = validation_errors;
            // The view format lists are built by the runtime's constructor
            Vulkan::TextureCacheRuntime runtime{device,  scheduler,     allocator,
                                                staging, blitter,       render_passes,
                                                descriptors, descriptor_queue};
            uint32_t missing = 0;
            for (uint32_t index = 1; index < VideoCore::Surface::MaxPixelFormat; ++index) {
                const auto format = static_cast<PixelFormat>(index);
                const VkFormat image_format =
                    Vulkan::MaxwellToVK::SurfaceFormat(device, Vulkan::FormatType::Optimal, false,
                                                       format)
                        .format;
                VideoCommon::ImageInfo list_info;
                list_info.format = format;
                list_info.all_view_formats = true;
                const std::span<const VkFormat> list = runtime.ViewFormats(list_info);
                if (std::ranges::find(list, image_format) == list.end()) {
                    std::fprintf(stderr, "  mode %u: pixel format %u (VkFormat %d) not in its list\n",
                                 static_cast<uint32_t>(mode), index, image_format);
                    ++missing;
                }
            }
            Check(missing == 0, "every image format is in its own view format list");
            uint32_t views = 0;
            for (const PixelFormat format :
                 {PixelFormat::ASTC_2D_8X6_SRGB, PixelFormat::ASTC_2D_8X6_UNORM,
                  PixelFormat::ASTC_2D_4X4_SRGB, PixelFormat::ASTC_2D_12X12_SRGB,
                  PixelFormat::BC1_RGBA_SRGB, PixelFormat::BC2_SRGB, PixelFormat::BC3_SRGB,
                  PixelFormat::BC7_SRGB, PixelFormat::A8B8G8R8_SRGB, PixelFormat::B8G8R8A8_SRGB}) {
                VideoCommon::ImageInfo info;
                info.format = format;
                info.type = VideoCommon::ImageType::e2D;
                info.size = {96, 96, 1};
                info.resources.levels = 1;
                info.resources.layers = 1;
                Vulkan::Image image{runtime, info, 0, 0};
                const VideoCommon::ImageViewInfo view_info{VideoCommon::ImageViewType::e2D, format};
                Vulkan::ImageView view{runtime, view_info, VideoCommon::ImageId{}, image};
                Check(view.Handle(Shader::TextureType::Color2D) != VK_NULL_HANDLE, "view made");
                ++views;
            }
            scheduler.Finish();
            const unsigned errors = validation_errors - errors_before;
            std::printf("mode %u: %u views, %u formats missing from their list, %u validation errors\n",
                        static_cast<uint32_t>(mode), views, missing, errors);
            Check(errors == 0, "no validation errors");
        }
        {
            const unsigned errors_before = validation_errors;
            videoSettings.resolution_info = {
                .up_scale = 2, .up_factor = 2.0f, .down_factor = 0.5f, .active = true};
            Vulkan::TextureCacheRuntime runtime{device,  scheduler,     allocator,
                                                staging, blitter,       render_passes,
                                                descriptors, descriptor_queue};
            CheckLimitedViewFormats(runtime, scheduler, true, false);
            CheckLimitedViewFormats(runtime, scheduler, false, false);
            CheckLimitedViewFormats(runtime, scheduler, true, true);
            Check(validation_errors == errors_before, "no validation errors with limited formats");
        }
        scheduler.Finish();
    }
    dispatch.vkDestroyDebugUtilsMessengerEXT(*instance, messenger, nullptr);
    if (failures) {
        std::printf("vulkan view formats: %d checks failed\n", failures);
        return 1;
    }
    std::puts("vulkan view formats: all checks passed");
    return 0;
}
