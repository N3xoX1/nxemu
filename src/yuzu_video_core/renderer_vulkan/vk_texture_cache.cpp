// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "common/alignment.h"
#include "common/bit_cast.h"
#include "common/bit_util.h"
#include "common/div_ceil.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "video_settings.h"

#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/null_image.h"
#include "yuzu_video_core/renderer_vulkan/present/scale_trace.h"

#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_depth_stencil_download.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/texture_cache/formatter.h"
#include "yuzu_video_core/texture_cache/reinterpret_copies.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/moltenvk_workarounds.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

using Tegra::Texture::SwizzleSource;
using Tegra::Texture::TextureFilter;
using Tegra::Texture::TextureMipmapFilter;
using Tegra::Texture::WrapMode;
using VideoCommon::BufferImageCopy;
using VideoCommon::ImageFlagBits;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCommon::SubresourceRange;
using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::IsPixelFormatASTC;
using VideoCore::Surface::IsPixelFormatInteger;
using VideoCore::Surface::SurfaceType;

namespace {
constexpr VkBorderColor ConvertBorderColor(const std::array<float, 4>& color) {
    if (color == std::array<float, 4>{0, 0, 0, 0}) {
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    } else if (color == std::array<float, 4>{0, 0, 0, 1}) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    } else if (color == std::array<float, 4>{1, 1, 1, 1}) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    }
    if (color[0] + color[1] + color[2] > 1.35f) {
        // If color elements are brighter than roughly 0.5 average, use white border
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    } else if (color[3] > 0.5f) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    } else {
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
}

/// The same for integer views, whose border color holds integers: white is one in each channel
constexpr VkBorderColor ConvertIntegerBorderColor(const std::array<uint32_t, 4>& color) {
    if (color[0] != 0 || color[1] != 0 || color[2] != 0) {
        return VK_BORDER_COLOR_INT_OPAQUE_WHITE;
    }
    return color[3] != 0 ? VK_BORDER_COLOR_INT_OPAQUE_BLACK
                         : VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
}

[[nodiscard]] VkImageType ConvertImageType(const ImageType type) {
    switch (type) {
    case ImageType::e1D:
        return VK_IMAGE_TYPE_1D;
    case ImageType::e2D:
    case ImageType::Linear:
        return VK_IMAGE_TYPE_2D;
    case ImageType::e3D:
        return VK_IMAGE_TYPE_3D;
    case ImageType::Buffer:
        break;
    }
    ASSERT_MSG(false, "Invalid image type={}", type);
    return {};
}

[[nodiscard]] VkSampleCountFlagBits GuestSampleCount(uint32_t num_samples) {
    switch (num_samples) {
    case 1:
        return VK_SAMPLE_COUNT_1_BIT;
    case 2:
        return VK_SAMPLE_COUNT_2_BIT;
    case 4:
        return VK_SAMPLE_COUNT_4_BIT;
    case 8:
        return VK_SAMPLE_COUNT_8_BIT;
    case 16:
        return VK_SAMPLE_COUNT_16_BIT;
    default:
        ASSERT_MSG(false, "Invalid number of samples={}", num_samples);
        return VK_SAMPLE_COUNT_1_BIT;
    }
}

[[nodiscard]] VkSampleCountFlagBits ConvertSampleCount(const Device& device, uint32_t num_samples) {
    return device.SupportedSampleCount(GuestSampleCount(num_samples));
}

[[nodiscard]] VkImageUsageFlags ImageUsageFlags(const Device& device, const MaxwellToVK::FormatInfo& info,
                                                PixelFormat format, VkSampleCountFlagBits samples) {
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT;
    if (info.attachable) {
        switch (VideoCore::Surface::GetFormatType(format)) {
        case VideoCore::Surface::SurfaceType::ColorTexture:
            usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            if (device.SupportsColorAttachmentFetch()) {
                usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
            }
            break;
        case VideoCore::Surface::SurfaceType::Depth:
        case VideoCore::Surface::SurfaceType::Stencil:
        case VideoCore::Surface::SurfaceType::DepthStencil:
            usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            break;
        default:
            ASSERT_MSG(false, "Invalid surface type");
            break;
        }
    }
    // VUID-VkImageCreateInfo-usage-00968
    if (info.storage && (samples == VK_SAMPLE_COUNT_1_BIT || device.IsStorageImageMultisampleSupported())) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    return usage;
}

[[nodiscard]] VkImageCreateInfo MakeImageCreateInfo(const Device& device, const ImageInfo& info) {
    const MaxwellToVK::FormatInfo format_info =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, info.format);
    VkImageCreateFlags flags{};
    if (info.type == ImageType::e2D && info.resources.layers >= 6 &&
        info.size.width == info.size.height && !device.HasBrokenCubeImageCompatibility()) {
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (info.type == ImageType::e3D) {
        flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    }
    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
    const VkSampleCountFlagBits samples = ConvertSampleCount(device, info.num_samples);
    return VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = format_info.format,
        .extent{
            .width = info.size.width >> samples_x,
            .height = Common::DivCeil(
                info.size.height >> samples_y,
                VideoCommon::HostRowScale(info, device.GetMaxImageDimension2D())),
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<uint32_t>(info.resources.levels),
        .arrayLayers = static_cast<uint32_t>(info.resources.layers),
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = ImageUsageFlags(device, format_info, info.format, samples),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
}

[[nodiscard]] VkImageCreateInfo MakeMsaaScratchImageCreateInfo(const Device& device,
                                                               const ImageInfo& info,
                                                               VkImageUsageFlags usage) {
    ImageInfo scratch_info = info;
    scratch_info.num_samples = 1;
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, scratch_info);
    image_ci.format =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, info.format).format;
    image_ci.usage = usage;
    return image_ci;
}

/// The largest RGBA8 image that TranscodeAstcToBcn decodes into. The CPU takes larger textures.
/// Also the limit of all the temporary memory together, unless a single texture needs more with its
/// blocks
constexpr uint64_t MAX_ASTC_SCRATCH_SIZE = 256ULL << 20;

/// Bytes of an RGBA8 image with every level and layer of the texture
[[nodiscard]] uint64_t AstcScratchSize(const ImageInfo& info) {
    uint64_t size = 0;
    for (int32_t level = 0; level < info.resources.levels; ++level) {
        const uint64_t width = std::max(info.size.width >> level, 1U);
        const uint64_t height = std::max(info.size.height >> level, 1U);
        size += width * height * 4;
    }
    return size * static_cast<uint64_t>(info.resources.layers);
}

/// ASTC that the GPU decodes and compresses to BC1, BC3 or BC7 itself
[[nodiscard]] bool WillUseGpuBcnTranscode(const Device& device, const ImageInfo& info) {
    return IsPixelFormatASTC(info.format) && !device.IsOptimalAstcSupported() &&
           info.type == ImageType::e2D && info.size.depth == 1 && info.num_samples == 1 &&
           videoSettings.accelerate_astc == AstcDecodeMode::Gpu &&
           videoSettings.astc_recompression != AstcRecompression::Uncompressed &&
           AstcScratchSize(info) <= MAX_ASTC_SCRATCH_SIZE &&
           // The shaders see all the guest blocks and all the compressed ones as one buffer each
           VideoCommon::CalculateGuestSizeInBytes(info) <= device.GetMaxStorageBufferRange() &&
           VideoCommon::CalculateConvertedSizeBytes(info) <= device.GetMaxStorageBufferRange();
}

/// Calls create(create_info) for the image
template <typename Func>
[[nodiscard]] std::invoke_result_t<Func, const VkImageCreateInfo&> WithImageCreateInfo(
    const Device& device, const ImageInfo& info, std::span<const VkFormat> view_formats,
    Func&& create) {
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, info);
    const VkImageFormatListCreateInfo image_format_list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = nullptr,
        .viewFormatCount = static_cast<uint32_t>(view_formats.size()),
        .pViewFormats = view_formats.data(),
    };
    const bool needs_astc_views = IsPixelFormatASTC(info.format) &&
                                  !device.IsOptimalAstcSupported() &&
                                  videoSettings.astc_recompression == AstcRecompression::Uncompressed;
    if (view_formats.size() > 1 || needs_astc_views) {
        image_ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (device.IsKhrImageFormatListSupported() && !view_formats.empty()) {
            image_ci.pNext = &image_format_list;
        }
    }
    return create(image_ci);
}

[[nodiscard]] vk::Image MakeImage(TextureCacheRuntime& runtime, const ImageInfo& info,
                                  std::span<const VkFormat> view_formats) {
    if (info.type == ImageType::Buffer) {
        return vk::Image{};
    }
    return WithImageCreateInfo(
        runtime.device, info, view_formats, [&](const VkImageCreateInfo& image_ci) -> vk::Image {
            if (vk::Image image = runtime.memory_allocator.TryCreateImage(image_ci)) {
                return image;
            }
            // As for the guest buffers: the staging pool holds most of the memory that can be freed
            // now
            static uint32_t logged{};
            if (logged++ < 32) {
                LOG_WARNING(Render_Vulkan,
                            "No memory for a {}x{} image; freeing staging buffers and retrying",
                            image_ci.extent.width, image_ci.extent.height);
            }
            runtime.staging_pool.ReleaseMemory();
            runtime.ReleaseAstcScratches();
            return runtime.memory_allocator.CreateImage(image_ci);
        });
}

[[nodiscard]] vk::ImageView MakeStorageView(const vk::Device& device, uint32_t level, VkImage image,
                                            VkFormat format) {
    static constexpr VkImageViewUsageCreateInfo storage_image_view_usage_create_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
    };
    return device.CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &storage_image_view_usage_create_info,
        .flags = 0,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        .format = format,
        .components{
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = level,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    });
}

[[nodiscard]] VkImageAspectFlags ImageAspectMask(PixelFormat format) {
    switch (VideoCore::Surface::GetFormatType(format)) {
    case VideoCore::Surface::SurfaceType::ColorTexture:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    case VideoCore::Surface::SurfaceType::Depth:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VideoCore::Surface::SurfaceType::Stencil:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VideoCore::Surface::SurfaceType::DepthStencil:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        ASSERT_MSG(false, "Invalid surface type");
        return VkImageAspectFlags{};
    }
}

[[nodiscard]] VkImageAspectFlags ImageViewAspectMask(const VideoCommon::ImageViewInfo& info) {
    if (info.IsRenderTarget()) {
        return ImageAspectMask(info.format);
    }
    bool any_r =
        std::ranges::any_of(info.Swizzle(), [](SwizzleSource s) { return s == SwizzleSource::R; });
    switch (info.format) {
    case PixelFormat::D24_UNORM_S8_UINT:
    case PixelFormat::D32_FLOAT_S8_UINT:
        // R = depth, G = stencil
        return any_r ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    case PixelFormat::S8_UINT_D24_UNORM:
        // R = stencil, G = depth
        return any_r ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    case PixelFormat::D16_UNORM:
    case PixelFormat::D32_FLOAT:
    case PixelFormat::X8_D24_UNORM:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case PixelFormat::S8_UINT:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

[[nodiscard]] VkComponentSwizzle ComponentSwizzle(SwizzleSource swizzle) {
    switch (swizzle) {
    case SwizzleSource::Zero:
        return VK_COMPONENT_SWIZZLE_ZERO;
    case SwizzleSource::R:
        return VK_COMPONENT_SWIZZLE_R;
    case SwizzleSource::G:
        return VK_COMPONENT_SWIZZLE_G;
    case SwizzleSource::B:
        return VK_COMPONENT_SWIZZLE_B;
    case SwizzleSource::A:
        return VK_COMPONENT_SWIZZLE_A;
    case SwizzleSource::OneFloat:
    case SwizzleSource::OneInt:
        return VK_COMPONENT_SWIZZLE_ONE;
    }
    ASSERT_MSG(false, "Invalid swizzle={}", swizzle);
    return VK_COMPONENT_SWIZZLE_ZERO;
}

[[nodiscard]] VkImageViewType ImageViewType(Shader::TextureType type) {
    switch (type) {
    case Shader::TextureType::Color1D:
        return VK_IMAGE_VIEW_TYPE_1D;
    case Shader::TextureType::Color2D:
    case Shader::TextureType::Color2DRect:
        return VK_IMAGE_VIEW_TYPE_2D;
    case Shader::TextureType::ColorCube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case Shader::TextureType::Color3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    case Shader::TextureType::ColorArray1D:
        return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case Shader::TextureType::ColorArray2D:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case Shader::TextureType::ColorArrayCube:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case Shader::TextureType::Buffer:
        ASSERT_MSG(false, "Texture buffers can't be image views");
        return VK_IMAGE_VIEW_TYPE_1D;
    }
    ASSERT_MSG(false, "Invalid image view type={}", type);
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] VkImageViewType ImageViewType(VideoCommon::ImageViewType type) {
    switch (type) {
    case VideoCommon::ImageViewType::e1D:
        return VK_IMAGE_VIEW_TYPE_1D;
    case VideoCommon::ImageViewType::e2D:
    case VideoCommon::ImageViewType::Rect:
        return VK_IMAGE_VIEW_TYPE_2D;
    case VideoCommon::ImageViewType::Cube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case VideoCommon::ImageViewType::e3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    case VideoCommon::ImageViewType::e1DArray:
        return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case VideoCommon::ImageViewType::e2DArray:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case VideoCommon::ImageViewType::CubeArray:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case VideoCommon::ImageViewType::Buffer:
        ASSERT_MSG(false, "Texture buffers can't be image views");
        return VK_IMAGE_VIEW_TYPE_1D;
    }
    ASSERT_MSG(false, "Invalid image view type={}", type);
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] VkImageSubresourceLayers MakeImageSubresourceLayers(
    VideoCommon::SubresourceLayers subresource, VkImageAspectFlags aspect_mask) {
    return VkImageSubresourceLayers{
        .aspectMask = aspect_mask,
        .mipLevel = static_cast<uint32_t>(subresource.base_level),
        .baseArrayLayer = static_cast<uint32_t>(subresource.base_layer),
        .layerCount = static_cast<uint32_t>(subresource.num_layers),
    };
}

[[nodiscard]] VkOffset3D MakeOffset3D(VideoCommon::Offset3D offset3d) {
    return VkOffset3D{
        .x = offset3d.x,
        .y = offset3d.y,
        .z = offset3d.z,
    };
}

[[nodiscard]] VkExtent3D MakeExtent3D(VideoCommon::Extent3D extent3d) {
    return VkExtent3D{
        .width = static_cast<uint32_t>(extent3d.width),
        .height = static_cast<uint32_t>(extent3d.height),
        .depth = static_cast<uint32_t>(extent3d.depth),
    };
}

[[nodiscard]] VkImageCopy MakeImageCopy(const VideoCommon::ImageCopy& copy,
                                        VkImageAspectFlags aspect_mask) noexcept {
    return VkImageCopy{
        .srcSubresource = MakeImageSubresourceLayers(copy.src_subresource, aspect_mask),
        .srcOffset = MakeOffset3D(copy.src_offset),
        .dstSubresource = MakeImageSubresourceLayers(copy.dst_subresource, aspect_mask),
        .dstOffset = MakeOffset3D(copy.dst_offset),
        .extent = MakeExtent3D(copy.extent),
    };
}

[[nodiscard]] VkBufferImageCopy MakeBufferImageCopy(const VideoCommon::ImageCopy& copy, bool is_src,
                                                    VkImageAspectFlags aspect_mask) noexcept {
    return VkBufferImageCopy{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = MakeImageSubresourceLayers(
            is_src ? copy.src_subresource : copy.dst_subresource, aspect_mask),
        .imageOffset = MakeOffset3D(is_src ? copy.src_offset : copy.dst_offset),
        .imageExtent = MakeExtent3D(copy.extent),
    };
}

[[maybe_unused]] [[nodiscard]] boost::container::small_vector<VkBufferCopy, 16>
TransformBufferCopies(std::span<const VideoCommon::BufferCopy> copies, size_t buffer_offset) {
    boost::container::small_vector<VkBufferCopy, 16> result(copies.size());
    std::ranges::transform(
        copies, result.begin(), [buffer_offset](const VideoCommon::BufferCopy& copy) {
            return VkBufferCopy{
                .srcOffset = static_cast<VkDeviceSize>(copy.src_offset + buffer_offset),
                .dstOffset = static_cast<VkDeviceSize>(copy.dst_offset),
                .size = static_cast<VkDeviceSize>(copy.size),
            };
        });
    return result;
}

[[nodiscard]] boost::container::small_vector<VkBufferImageCopy, 16> TransformBufferImageCopies(
    std::span<const BufferImageCopy> copies, size_t buffer_offset, VkImageAspectFlags aspect_mask) {
    struct Maker {
        VkBufferImageCopy operator()(const BufferImageCopy& copy) const {
            return VkBufferImageCopy{
                .bufferOffset = copy.buffer_offset + buffer_offset,
                .bufferRowLength = copy.buffer_row_length,
                .bufferImageHeight = copy.buffer_image_height,
                .imageSubresource =
                    {
                        .aspectMask = aspect_mask,
                        .mipLevel = static_cast<uint32_t>(copy.image_subresource.base_level),
                        .baseArrayLayer = static_cast<uint32_t>(copy.image_subresource.base_layer),
                        .layerCount = static_cast<uint32_t>(copy.image_subresource.num_layers),
                    },
                .imageOffset =
                    {
                        .x = copy.image_offset.x,
                        .y = copy.image_offset.y,
                        .z = copy.image_offset.z,
                    },
                .imageExtent =
                    {
                        .width = copy.image_extent.width,
                        .height = copy.image_extent.height,
                        .depth = copy.image_extent.depth,
                    },
            };
        }
        size_t buffer_offset;
        VkImageAspectFlags aspect_mask;
    };
    if (aspect_mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        boost::container::small_vector<VkBufferImageCopy, 16> result(copies.size() * 2);
        std::ranges::transform(copies, result.begin(),
                               Maker{buffer_offset, VK_IMAGE_ASPECT_DEPTH_BIT});
        std::ranges::transform(copies, result.begin() + copies.size(),
                               Maker{buffer_offset, VK_IMAGE_ASPECT_STENCIL_BIT});
        return result;
    } else {
        boost::container::small_vector<VkBufferImageCopy, 16> result(copies.size());
        std::ranges::transform(copies, result.begin(), Maker{buffer_offset, aspect_mask});
        return result;
    }
}

[[nodiscard]] VkImageSubresourceRange MakeSubresourceRange(VkImageAspectFlags aspect_mask,
                                                           const SubresourceRange& range) {
    return VkImageSubresourceRange{
        .aspectMask = aspect_mask,
        .baseMipLevel = static_cast<uint32_t>(range.base.level),
        .levelCount = static_cast<uint32_t>(range.extent.levels),
        .baseArrayLayer = static_cast<uint32_t>(range.base.layer),
        .layerCount = static_cast<uint32_t>(range.extent.layers),
    };
}

[[nodiscard]] VkImageSubresourceRange MakeSubresourceRange(const ImageView* image_view) {
    SubresourceRange range = image_view->range;
    if (True(image_view->flags & VideoCommon::ImageViewFlagBits::Slice)) {
        // Slice image views always affect a single layer, but their subresource range corresponds
        // to the slice. Override the value to affect a single layer.
        range.base.layer = 0;
        range.extent.layers = 1;
    }
    return MakeSubresourceRange(ImageAspectMask(image_view->format), range);
}

[[nodiscard]] VkImageSubresourceLayers MakeSubresourceLayers(const ImageView* image_view) {
    return VkImageSubresourceLayers{
        .aspectMask = ImageAspectMask(image_view->format),
        .mipLevel = static_cast<uint32_t>(image_view->range.base.level),
        .baseArrayLayer = static_cast<uint32_t>(image_view->range.base.layer),
        .layerCount = static_cast<uint32_t>(image_view->range.extent.layers),
    };
}

[[nodiscard]] SwizzleSource ConvertGreenRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::G:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapBlueRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::R:
        return SwizzleSource::B;
    case SwizzleSource::B:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapGreenRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::R:
        return SwizzleSource::G;
    case SwizzleSource::G:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapSpecial(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::A:
        return SwizzleSource::R;
    case SwizzleSource::R:
        return SwizzleSource::A;
    case SwizzleSource::G:
        return SwizzleSource::B;
    case SwizzleSource::B:
        return SwizzleSource::G;
    default:
        return value;
    }
}

void CopyBufferToImage(vk::CommandBuffer cmdbuf, VkBuffer src_buffer, VkImage image,
                       VkImageAspectFlags aspect_mask, bool is_initialized,
                       std::span<const VkBufferImageCopy> copies) {
    static constexpr VkAccessFlags WRITE_ACCESS_FLAGS =
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    static constexpr VkAccessFlags READ_ACCESS_FLAGS = VK_ACCESS_SHADER_READ_BIT |
                                                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    const VkImageMemoryBarrier read_barrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = WRITE_ACCESS_FLAGS,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = is_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    };
    const VkImageMemoryBarrier write_barrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = WRITE_ACCESS_FLAGS | READ_ACCESS_FLAGS,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           read_barrier);
    cmdbuf.CopyBufferToImage(src_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copies);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                           write_barrier);
}

[[nodiscard]] VkImageBlit MakeImageBlit(const Region2D& dst_region, const Region2D& src_region,
                                        const VkImageSubresourceLayers& dst_layers,
                                        const VkImageSubresourceLayers& src_layers) {
    return VkImageBlit{
        .srcSubresource = src_layers,
        .srcOffsets =
            {
                {
                    .x = src_region.start.x,
                    .y = src_region.start.y,
                    .z = 0,
                },
                {
                    .x = src_region.end.x,
                    .y = src_region.end.y,
                    .z = 1,
                },
            },
        .dstSubresource = dst_layers,
        .dstOffsets =
            {
                {
                    .x = dst_region.start.x,
                    .y = dst_region.start.y,
                    .z = 0,
                },
                {
                    .x = dst_region.end.x,
                    .y = dst_region.end.y,
                    .z = 1,
                },
            },
    };
}

/// Returns true when both regions have the same size and neither is flipped or empty.
[[nodiscard]] bool CanDirectCopy(const Region2D& dst_region, const Region2D& src_region) {
    const int32_t width = src_region.end.x - src_region.start.x;
    const int32_t height = src_region.end.y - src_region.start.y;
    return width > 0 && height > 0 && dst_region.end.x - dst_region.start.x == width &&
           dst_region.end.y - dst_region.start.y == height;
}

[[nodiscard]] VkImageCopy MakeImageCopy(const Region2D& dst_region, const Region2D& src_region,
                                        const VkImageSubresourceLayers& dst_layers,
                                        const VkImageSubresourceLayers& src_layers) {
    return VkImageCopy{
        .srcSubresource = src_layers,
        .srcOffset =
            {
                .x = src_region.start.x,
                .y = src_region.start.y,
                .z = 0,
            },
        .dstSubresource = dst_layers,
        .dstOffset =
            {
                .x = dst_region.start.x,
                .y = dst_region.start.y,
                .z = 0,
            },
        .extent =
            {
                .width = static_cast<uint32_t>(src_region.end.x - src_region.start.x),
                .height = static_cast<uint32_t>(src_region.end.y - src_region.start.y),
                .depth = 1,
            },
    };
}

[[nodiscard]] VkImageResolve MakeImageResolve(const Region2D& dst_region,
                                              const Region2D& src_region,
                                              const VkImageSubresourceLayers& dst_layers,
                                              const VkImageSubresourceLayers& src_layers) {
    return VkImageResolve{
        .srcSubresource = src_layers,
        .srcOffset =
            {
                .x = src_region.start.x,
                .y = src_region.start.y,
                .z = 0,
            },
        .dstSubresource = dst_layers,
        .dstOffset =
            {
                .x = dst_region.start.x,
                .y = dst_region.start.y,
                .z = 0,
            },
        .extent =
            {
                .width = static_cast<uint32_t>(dst_region.end.x - dst_region.start.x),
                .height = static_cast<uint32_t>(dst_region.end.y - dst_region.start.y),
                .depth = 1,
            },
    };
}

void TryTransformSwizzleIfNeeded(PixelFormat format, std::array<SwizzleSource, 4>& swizzle,
                                 bool emulate_bgr565, bool emulate_a4b4g4r4) {
    switch (format) {
    case PixelFormat::A1B5G5R5_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapBlueRed);
        break;
    case PixelFormat::B5G6R5_UNORM:
        if (emulate_bgr565) {
            std::ranges::transform(swizzle, swizzle.begin(), SwapBlueRed);
        }
        break;
    case PixelFormat::A5B5G5R1_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapSpecial);
        break;
    case PixelFormat::G4R4_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapGreenRed);
        break;
    case PixelFormat::A4B4G4R4_UNORM:
        if (emulate_a4b4g4r4) {
            std::ranges::reverse(swizzle);
        }
        break;
    default:
        break;
    }
}

struct RangedBarrierRange {
    uint32_t min_mip = std::numeric_limits<uint32_t>::max();
    uint32_t max_mip = std::numeric_limits<uint32_t>::min();
    uint32_t min_layer = std::numeric_limits<uint32_t>::max();
    uint32_t max_layer = std::numeric_limits<uint32_t>::min();

    void AddLayers(const VkImageSubresourceLayers& layers) {
        min_mip = std::min(min_mip, layers.mipLevel);
        max_mip = std::max(max_mip, layers.mipLevel + 1);
        min_layer = std::min(min_layer, layers.baseArrayLayer);
        max_layer = std::max(max_layer, layers.baseArrayLayer + layers.layerCount);
    }

    VkImageSubresourceRange SubresourceRange(VkImageAspectFlags aspect_mask) const noexcept {
        return VkImageSubresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = min_mip,
            .levelCount = max_mip - min_mip,
            .baseArrayLayer = min_layer,
            .layerCount = max_layer - min_layer,
        };
    }
};

[[nodiscard]] VkFormat Format(Shader::ImageFormat format) {
    switch (format) {
    case Shader::ImageFormat::Typeless:
        break;
    case Shader::ImageFormat::R8_SINT:
        return VK_FORMAT_R8_SINT;
    case Shader::ImageFormat::R8_UINT:
        return VK_FORMAT_R8_UINT;
    case Shader::ImageFormat::R16_UINT:
        return VK_FORMAT_R16_UINT;
    case Shader::ImageFormat::R16_SINT:
        return VK_FORMAT_R16_SINT;
    case Shader::ImageFormat::R32_UINT:
        return VK_FORMAT_R32_UINT;
    case Shader::ImageFormat::R32G32_UINT:
        return VK_FORMAT_R32G32_UINT;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return VK_FORMAT_R32G32B32A32_UINT;
    }
    ASSERT_MSG(false, "Invalid image format={}", format);
    return VK_FORMAT_R32_UINT;
}

[[nodiscard]] uint32_t BytesPerTexel(Shader::ImageFormat format) {
    switch (format) {
    case Shader::ImageFormat::R8_SINT:
    case Shader::ImageFormat::R8_UINT:
        return 1;
    case Shader::ImageFormat::R16_UINT:
    case Shader::ImageFormat::R16_SINT:
        return 2;
    case Shader::ImageFormat::R32G32_UINT:
        return 8;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return 16;
    default:
        return 4;
    }
}

void BlitScale(Scheduler& scheduler, VkImage src_image, VkImage dst_image, const ImageInfo& info,
               VkImageAspectFlags aspect_mask, const Settings::ResolutionScalingInfo& resolution,
               bool up_scaling = true) {
    const bool is_2d = info.type == ImageType::e2D;
    const VideoCommon::SubresourceExtent resources = info.resources;
    const int32_t num_levels = VideoCommon::ScaledImageInfo(info, resolution).resources.levels;
    const VkExtent2D extent{
        .width = info.size.width,
        .height = info.size.height,
    };
    // Depth and integer formats must use NEAREST filter for blits.
    const bool is_color{aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT};
    const bool is_bilinear{is_color && !IsPixelFormatInteger(info.format)};
    const VkFilter vk_filter = is_bilinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, extent, resources, num_levels, aspect_mask, resolution,
                      is_2d, vk_filter, up_scaling](vk::CommandBuffer cmdbuf) {
        const VkOffset2D src_size{
            .x = static_cast<int32_t>(up_scaling ? extent.width : resolution.ScaleUp(extent.width)),
            .y = static_cast<int32_t>(is_2d && up_scaling ? extent.height
                                                      : resolution.ScaleUp(extent.height)),
        };
        const VkOffset2D dst_size{
            .x = static_cast<int32_t>(up_scaling ? resolution.ScaleUp(extent.width) : extent.width),
            .y = static_cast<int32_t>(is_2d && up_scaling ? resolution.ScaleUp(extent.height)
                                                      : extent.height),
        };
        boost::container::small_vector<VkImageBlit, 4> regions;
        regions.reserve(num_levels);
        for (int32_t level = 0; level < num_levels; level++) {
            regions.push_back({
                .srcSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<uint32_t>(level),
                    .baseArrayLayer = 0,
                    .layerCount = static_cast<uint32_t>(resources.layers),
                },
                .srcOffsets{
                    {
                        .x = 0,
                        .y = 0,
                        .z = 0,
                    },
                    {
                        .x = std::max(1, src_size.x >> level),
                        .y = std::max(1, src_size.y >> level),
                        .z = 1,
                    },
                },
                .dstSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<uint32_t>(level),
                    .baseArrayLayer = 0,
                    .layerCount = static_cast<uint32_t>(resources.layers),
                },
                .dstOffsets{
                    {
                        .x = 0,
                        .y = 0,
                        .z = 0,
                    },
                    {
                        .x = std::max(1, dst_size.x >> level),
                        .y = std::max(1, dst_size.y >> level),
                        .z = 1,
                    },
                },
            });
        }
        const VkImageSubresourceRange subresource_range{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = static_cast<uint32_t>(num_levels),
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array read_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = subresource_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, // Discard contents
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = subresource_range,
            },
        };
        const std::array write_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = subresource_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = subresource_range,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, nullptr, nullptr, read_barriers);
        cmdbuf.BlitImage(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regions, vk_filter);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, nullptr, nullptr, write_barriers);
    });
}

/// Returns the color channels a format stores, those it lacks read as 0, 0 and 1
[[nodiscard]] size_t NumColorChannels(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
        return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
        return 2;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
        return 3;
    default:
        return 4;
    }
}

VkImageMemoryBarrier InitialLayoutBarrier(VkImage image, VkImageAspectFlags aspect_mask) {
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_NONE,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    };
}

void RecordInitialLayout(Scheduler& scheduler, VkImage image, VkImageAspectFlags aspect_mask) {
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([barrier = InitialLayoutBarrier(image, aspect_mask)](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });
}

std::vector<VkFormat> CompressedViewFormats(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return {VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32};
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
    default:
        return {format};
    }
}

Region2D LevelRegion(VideoCommon::Extent2D size, int32_t level) {
    return Region2D{
        .start = {0, 0},
        .end = {static_cast<int32_t>(std::max(1U, size.width >> level)),
                static_cast<int32_t>(std::max(1U, size.height >> level))},
    };
}

} // Anonymous namespace

TextureCacheRuntime::TextureCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                         MemoryAllocator& memory_allocator_,
                                         StagingBufferPool& staging_buffer_pool_,
                                         BlitImageHelper& blit_image_helper_,
                                         RenderPassCache& render_pass_cache_,
                                         DescriptorPool& descriptor_pool,
                                         ComputePassDescriptorQueue& compute_pass_descriptor_queue)
    : HostRuntimeCore{scheduler_, staging_buffer_pool_}, device{device_},
      memory_allocator{memory_allocator_}, blit_image_helper{blit_image_helper_},
      render_pass_cache{render_pass_cache_}, resolution{videoSettings.resolution_info} {
    if (const std::optional<VideoCommon::Bindless::Capacity> capacity = BindlessHeap::Choose(device)) {
        // Before any pipeline is built: without the heap, pipelines and their cache keys take
        // per-draw texture descriptors
        try {
            bindless_heap = std::make_unique<BindlessHeap>(device, scheduler, *capacity);
        } catch (const vk::Exception& exception) {
            LOG_WARNING(Render_Vulkan,
                        "Bindless textures unavailable, the global set was refused ({}): using "
                        "per-draw texture descriptors",
                        exception.what());
        }
    }
    if (videoSettings.accelerate_astc == AstcDecodeMode::Gpu && !device.IsOptimalAstcSupported()) {
        astc_decoder_pass.emplace(device, scheduler, descriptor_pool, staging_pool,
                                  compute_pass_descriptor_queue, memory_allocator);
        if (videoSettings.astc_recompression != AstcRecompression::Uncompressed) {
            bc_encoder_pass.emplace(device, scheduler, descriptor_pool,
                                    compute_pass_descriptor_queue,
                                    videoSettings.astc_recompression == AstcRecompression::Bc7);
        }
    }
    bl2d_buffer_unswizzle_pass.emplace(device, scheduler, descriptor_pool,
                                       staging_pool, compute_pass_descriptor_queue);
    depth_stencil_pack_pass.emplace(device, scheduler, descriptor_pool,
                                    compute_pass_descriptor_queue);
    if (device.IsStorageImageMultisampleSupported()) {
        msaa_copy_pass = std::make_unique<MSAACopyPass>(
            device, scheduler, descriptor_pool, staging_pool, compute_pass_descriptor_queue);
    }
    if (!device.IsKhrImageFormatListSupported()) {
        return;
    }
    // Turnip only compresses an image when all of its view formats compress alike
    limits_view_formats = device.GetDriverID() == VK_DRIVER_ID_MESA_TURNIP;
    for (size_t index_a = 0; index_a < VideoCore::Surface::MaxPixelFormat; index_a++) {
        const VideoCore::Surface::PixelFormat image_format = static_cast<PixelFormat>(index_a);
        if (IsPixelFormatASTC(image_format) && !device.IsOptimalAstcSupported() &&
            videoSettings.astc_recompression == AstcRecompression::Uncompressed) {
            view_formats[index_a].push_back(VK_FORMAT_R8G8B8A8_UNORM);
        }
        for (size_t index_b = 0; index_b < VideoCore::Surface::MaxPixelFormat; index_b++) {
            const VideoCore::Surface::PixelFormat view_format = static_cast<PixelFormat>(index_b);
            if (VideoCore::Surface::IsViewCompatible(image_format, view_format, false, true)) {
                const MaxwellToVK::FormatInfo view_info =
                    MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, view_format);
                view_formats[index_a].push_back(view_info.format);
            }
        }
        // A transcoded image is made without sRGB (MakeImageCreateInfo), its views with it. When
        // the view class has no linear twin of an sRGB format (ASTC 8x6 recompressed to BC3, BC1-3
        // decoded to RGBA8), the list held the sRGB format alone: the image was not mutable and
        // its own sRGB view broke VUID-VkImageViewCreateInfo-image-01762. The image's own format
        // goes in the list too. Native formats keep sRGB in the image format and add nothing.
        const MaxwellToVK::FormatInfo image_format_info =
            MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, image_format);
        const VkFormat image_vk_format = image_format_info.format;
        if (std::ranges::find(view_formats[index_a], image_vk_format) ==
            view_formats[index_a].end()) {
            view_formats[index_a].push_back(image_vk_format);
        }
        if (limits_view_formats && image_format_info.attachable &&
            VideoCore::Surface::GetFormatType(image_format) == SurfaceType::ColorTexture) {
            compressed_view_formats[index_a] = CompressedViewFormats(image_vk_format);
        }
    }
}

bool TextureCacheRuntime::HasLimitedViewFormats(const ImageInfo & info) const
{
    // Samples drawn to the slices of a volume are only kept in a scratch image tied to its storage
    return !compressed_view_formats[static_cast<size_t>(info.format)].empty() &&
           !info.all_view_formats && info.type != ImageType::e3D;
}

std::span<const VkFormat> TextureCacheRuntime::ViewFormats(const ImageInfo & info) const
{
    const size_t index = static_cast<size_t>(info.format);
    return HasLimitedViewFormats(info) ? compressed_view_formats[index] : view_formats[index];
}

bool TextureCacheRuntime::CanView(const ImageInfo & info, VkFormat view_format) const
{
    return !HasLimitedViewFormats(info) ||
           std::ranges::find(ViewFormats(info), view_format) != ViewFormats(info).end();
}

bool TextureCacheRuntime::CanView(const ImageInfo & info, PixelFormat view_format) const
{
    return CanView(info,
                   MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, view_format).format);
}

const std::atomic<uint64_t>* TextureCacheRuntime::ReadbackTickSource() const {
    return scheduler.GetMasterSemaphore().CurrentTickPtr();
}

bool TextureCacheRuntime::ShouldReinterpret(Image& dst, Image& src) {
    if (VideoCore::Surface::GetFormatType(dst.info.format) ==
            VideoCore::Surface::SurfaceType::DepthStencil &&
        !device.IsExtShaderStencilExportSupported()) {
        return true;
    }
    if (dst.info.format == PixelFormat::D32_FLOAT_S8_UINT ||
        src.info.format == PixelFormat::D32_FLOAT_S8_UINT) {
        return true;
    }
    return false;
}

VkBuffer TextureCacheRuntime::GetTemporaryBuffer(size_t needed_size) {
    static constexpr VkBufferUsageFlags flags =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    const vk::Buffer* const buffer =
        temporary_buffers.Get(needed_size, scheduler.CurrentTick(), [this](size_t size) {
            return memory_allocator.CreateBuffer(
                {
                    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .size = size,
                    .usage = flags,
                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                    .queueFamilyIndexCount = 0,
                    .pQueueFamilyIndices = nullptr,
                },
                MemoryUsage::DeviceLocal);
        });
    return buffer ? **buffer : VK_NULL_HANDLE;
}

bool TextureCacheRuntime::NeedsAliasCopyThroughBuffer() const noexcept {
    return device.GetDriverID() == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
}

bool TextureCacheRuntime::CopyImageThroughBuffer(Image& dst, Image& src,
                                                 std::span<const VideoCommon::ImageCopy> copies) {
    if (dst.info.num_samples != 1 || src.info.num_samples != 1 ||
        dst.AspectMask() != VK_IMAGE_ASPECT_COLOR_BIT ||
        src.AspectMask() != VK_IMAGE_ASPECT_COLOR_BIT ||
        DefaultBlockWidth(src.info.format) != 1 || DefaultBlockHeight(src.info.format) != 1 ||
        DefaultBlockWidth(dst.info.format) != 1 || DefaultBlockHeight(dst.info.format) != 1 ||
        BytesPerBlock(dst.info.format) != BytesPerBlock(src.info.format)) {
        return false;
    }
    // The buffer holds raw texels, so formats of the same texel size copy as they are
    ReinterpretImage(dst, src, copies);
    return true;
}

void TextureCacheRuntime::ReinterpretImage(Image& dst, Image& src,
                                           std::span<const VideoCommon::ImageCopy> copies) {
    if (copies.empty()) {
        return;
    }
    boost::container::small_vector<VkBufferImageCopy, 16> vk_in_copies;
    boost::container::small_vector<VkBufferImageCopy, 16> vk_out_copies;
    vk_in_copies.reserve(copies.size());
    vk_out_copies.reserve(copies.size());
    const VkImageAspectFlags src_aspect_mask = src.AspectMask();
    const VkImageAspectFlags dst_aspect_mask = dst.AspectMask();
    const uint32_t src_block_size = BytesPerBlock(src.info.format);
    const uint32_t dst_block_size = BytesPerBlock(dst.info.format);
    const uint32_t bpp_in = src_block_size / DefaultBlockWidth(src.info.format);
    const uint32_t bpp_out = dst_block_size / DefaultBlockWidth(dst.info.format);
    const size_t alignment = std::max({4U, src_block_size, dst_block_size});
    size_t total_size = 0;
    for (const VideoCommon::ImageCopy& copy : copies) {
        VideoCommon::ImageCopy source = copy;
        source.src_offset.x = (bpp_out * copy.src_offset.x) / bpp_in;
        source.extent.width = (bpp_out * copy.extent.width) / bpp_in;
        VkBufferImageCopy& in = vk_in_copies.emplace_back(MakeBufferImageCopy(source, true, src_aspect_mask));
        VkBufferImageCopy& out = vk_out_copies.emplace_back(MakeBufferImageCopy(copy, false, dst_aspect_mask));
        // Keep scratch ranges separate for each copy region.
        total_size = Common::AlignUp(total_size, alignment);
        in.bufferOffset = total_size;
        out.bufferOffset = total_size;
        total_size += static_cast<size_t>(copy.extent.width) * copy.extent.height *
                      copy.extent.depth * dst_block_size * copy.dst_subresource.num_layers;
    }
    const VkBuffer copy_buffer = GetTemporaryBuffer(total_size);
    const VkImage dst_image = dst.Handle();
    const VkImage src_image = src.Handle();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, copy_buffer, src_aspect_mask, dst_aspect_mask,
                      vk_in_copies, vk_out_copies](vk::CommandBuffer cmdbuf) {
        RangedBarrierRange dst_range;
        RangedBarrierRange src_range;
        for (const VkBufferImageCopy& copy : vk_in_copies) {
            src_range.AddLayers(copy.imageSubresource);
        }
        for (const VkBufferImageCopy& copy : vk_out_copies) {
            dst_range.AddLayers(copy.imageSubresource);
        }
        static constexpr VkMemoryBarrier TRANSFER_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        const std::array pre_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(src_aspect_mask),
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(dst_aspect_mask),
            },
        };
        const std::array post_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(src_aspect_mask),
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(dst_aspect_mask),
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, {}, {}, pre_barriers);

        cmdbuf.CopyImageToBuffer(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy_buffer,
                                 vk_in_copies);
        // Only the scratch write -> read needs visibility between the two transfers.
        // Restore both image layouts together after the buffer-to-image copy.
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, TRANSFER_BARRIER);
        cmdbuf.CopyBufferToImage(copy_buffer, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 vk_out_copies);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, {}, {}, post_barriers);
    });
}

void TextureCacheRuntime::BlitImage(Framebuffer* dst_framebuffer, ImageView& dst, ImageView& src,
                                    const Region2D& dst_region, const Region2D& src_region,
                                    VideoCommon::IR::BlitFilter filter,
                                    VideoCommon::IR::BlitOperation operation) {
    const VkImageAspectFlags aspect_mask = ImageAspectMask(src.format);
    const bool is_dst_msaa = dst.Samples() != VK_SAMPLE_COUNT_1_BIT;
    const bool is_src_msaa = src.Samples() != VK_SAMPLE_COUNT_1_BIT;
    if (aspect_mask != ImageAspectMask(dst.format)) {
        UNIMPLEMENTED_MSG("Incompatible blit from format {} to {}", src.format, dst.format);
        return;
    }
    if (aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT && !is_src_msaa && !is_dst_msaa) {
        blit_image_helper.BlitColor(dst_framebuffer, src.Handle(Shader::TextureType::Color2D),
                                    dst_region, src_region, filter, operation);
        return;
    }
    ASSERT(src.format == dst.format);
    const bool is_resolve = is_src_msaa && !is_dst_msaa;
    const bool is_msaa_to_msaa = is_src_msaa && is_dst_msaa;
    const bool same_extent = CanDirectCopy(dst_region, src_region);
    // vkCmdBlitImage does not accept multisampled images. A copy keeps every sample.
    const bool direct_msaa_copy =
        is_msaa_to_msaa && src.Samples() == dst.Samples() && same_extent;
    if (is_src_msaa || is_dst_msaa) {
        if (operation != VideoCommon::IR::BlitOperation::SrcCopy) {
            UNIMPLEMENTED_MSG("MSAA blit with operation {}", static_cast<uint32_t>(operation));
            return;
        }
        if (!is_src_msaa) {
            UNIMPLEMENTED_MSG("Blit from a single-sample image to an MSAA image");
            return;
        }
        if ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0 && !direct_msaa_copy) {
            if (is_resolve && same_extent &&
                dst_region.start.x == src_region.start.x && dst_region.start.y == src_region.start.y &&
                dst_region.end.x == src_region.end.x && dst_region.end.y == src_region.end.y &&
                blit_image_helper.TryResolveDepthStencilMSAA(dst, src, dst_region))
            {
                return;
            }
            // Scaling and flips still use the shader fallback.

            if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) {
                UNIMPLEMENTED_MSG("Stencil-only MSAA blit");
                return;
            }
            blit_image_helper.BlitDepthStencilMSAA(dst_framebuffer, src, dst_region, src_region);
            return;
        }
        if (aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT && !direct_msaa_copy &&
            (is_msaa_to_msaa || !same_extent)) {
            // vkCmdResolveImage cannot scale or flip.
            blit_image_helper.BlitColorMSAA(dst_framebuffer, src, dst_region, src_region, filter);
            return;
        }
    }
    if (!direct_msaa_copy &&
        aspect_mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        const VideoCore::Surface::PixelFormat format = src.format;
        const bool can_blit_depth_stencil = [this, format] {
            switch (format) {
            case VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT:
            case VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM:
                return device.IsBlitDepth24Stencil8Supported();
            case VideoCore::Surface::PixelFormat::D32_FLOAT_S8_UINT:
                return device.IsBlitDepth32Stencil8Supported();
            default:
                UNREACHABLE();
            }
        }();
        if (!can_blit_depth_stencil) {
            blit_image_helper.BlitDepthStencil(dst_framebuffer, src.DepthView(), src.StencilView(),
                                               dst_region, src_region, filter, operation);
            return;
        }
    }
    ASSERT(operation == VideoCommon::IR::BlitOperation::SrcCopy);

    const VkImage dst_image = dst.ImageHandle();
    const VkImage src_image = src.ImageHandle();
    const VkImageSubresourceLayers dst_layers = MakeSubresourceLayers(&dst);
    const VkImageSubresourceLayers src_layers = MakeSubresourceLayers(&src);
    // Keep same-image blits/copies in GENERAL: transitioning the whole image to
    // TRANSFER_DST_OPTIMAL would contradict srcImageLayout = GENERAL.
    const VkImageLayout dst_layout =
        src_image == dst_image ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([filter, dst_region, src_region, dst_image, src_image, dst_layers, src_layers,
                      aspect_mask, is_resolve, direct_msaa_copy, dst_layout](vk::CommandBuffer cmdbuf) {
        const std::array read_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange{
                    .aspectMask = aspect_mask,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = dst_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange{
                    .aspectMask = aspect_mask,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
        };
        VkImageMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = dst_layout,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst_image,
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, nullptr, nullptr, read_barriers);
        if (is_resolve) {
            cmdbuf.ResolveImage(src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                                MakeImageResolve(dst_region, src_region, dst_layers, src_layers));
        } else if (direct_msaa_copy) {
            cmdbuf.CopyImage(src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                             MakeImageCopy(dst_region, src_region, dst_layers, src_layers));
        } else {
            const bool is_linear = filter == VideoCommon::IR::BlitFilter::Bilinear;
            const VkFilter vk_filter = is_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            cmdbuf.BlitImage(
                src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                MakeImageBlit(dst_region, src_region, dst_layers, src_layers), vk_filter);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, write_barrier);
    });
}

void TextureCacheRuntime::ConvertImage(Framebuffer* dst, ImageView& dst_view, ImageView& src_view) {
    switch (dst_view.format) {
    case PixelFormat::R16_UNORM:
        if (src_view.format == PixelFormat::D16_UNORM) {
            return blit_image_helper.ConvertD16ToR16(dst, src_view);
        }
        break;
    case PixelFormat::A8B8G8R8_SRGB:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::A8B8G8R8_UNORM:
        if (src_view.format == PixelFormat::S8_UINT_D24_UNORM) {
            return blit_image_helper.ConvertD24S8ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::D24_UNORM_S8_UINT) {
            return blit_image_helper.ConvertS8D24ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::B8G8R8A8_SRGB:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::B8G8R8A8_UNORM:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::R32_FLOAT:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32ToR32(dst, src_view);
        }
        break;
    case PixelFormat::D16_UNORM:
        if (src_view.format == PixelFormat::R16_UNORM) {
            return blit_image_helper.ConvertR16ToD16(dst, src_view);
        }
        break;
    case PixelFormat::S8_UINT_D24_UNORM:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM) {
            return blit_image_helper.ConvertABGR8ToD24S8(dst, src_view);
        }
        if (src_view.format == PixelFormat::B8G8R8A8_UNORM) {
            return blit_image_helper.ConvertABGR8ToS8D24(dst, src_view);
        }
        break;
    case PixelFormat::D32_FLOAT:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM ||
            src_view.format == PixelFormat::A8B8G8R8_SRGB ||
            src_view.format == PixelFormat::B8G8R8A8_SRGB) {
            return blit_image_helper.ConvertABGR8ToD32F(dst, src_view);
        }
        if (src_view.format == PixelFormat::R32_FLOAT) {
            return blit_image_helper.ConvertR32ToD32(dst, src_view);
        }
        break;
    case PixelFormat::D24_UNORM_S8_UINT:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM) {
            return blit_image_helper.ConvertABGR8ToS8D24(dst, src_view);
        }
        if (src_view.format == PixelFormat::B8G8R8A8_UNORM) {
            return blit_image_helper.ConvertABGR8ToD24S8(dst, src_view);
        }
        break;
    default:
        break;
    }
    UNIMPLEMENTED_MSG("Unimplemented format copy from {} to {}", src_view.format, dst_view.format);
}

namespace {
constexpr bool IndependentSlices(const VkImageSubresourceLayers& a,
                                 const VkImageSubresourceLayers& b) noexcept {
    return a.layerCount && b.layerCount &&
           (a.mipLevel != b.mipLevel ||
            uint64_t{a.baseArrayLayer} + a.layerCount <= b.baseArrayLayer ||
            uint64_t{b.baseArrayLayer} + b.layerCount <= a.baseArrayLayer);
}

static_assert(IndependentSlices({1, 0, 0, 2}, {1, 0, 2, 1}));
static_assert(IndependentSlices({1, 1, 0, 1}, {1, 0, 0, 1}));
static_assert(!IndependentSlices({1, 0, 1, 2}, {1, 0, 0, 2}));
static_assert(!IndependentSlices({1, 0, 1, 0}, {1, 0, 0, 1}));

struct ImageCopyBatch {
    static constexpr size_t Capacity = 6;
    struct Job {
        VkImage dst_image;
        VkImage src_image;
        size_t first;
        size_t count;
    };
    boost::container::static_vector<Job, Capacity> jobs;
    // All jobs share one inline region array; size 6 avoids heap spills for single-region batches.
    boost::container::small_vector<VkImageCopy, Capacity> regions;

    bool TryAppend(ImageCopyBatch& next) {
        if (jobs.size() == Capacity) {
            return false;
        }
        Job incoming = next.jobs.front();
        for (const Job& job : jobs) {
            if (job.dst_image == incoming.src_image || job.src_image == incoming.dst_image) {
                return false;
            }
            if (job.dst_image == incoming.dst_image &&
                (job.count != 1 || incoming.count != 1 ||
                 !IndependentSlices(regions[job.first].dstSubresource,
                                    next.regions.front().dstSubresource))) {
                return false;
            }
        }
        incoming.first = regions.size();
        regions.insert(regions.end(), next.regions.begin(), next.regions.end());
        jobs.push_back(incoming);
        return true;
    }

    void operator()(vk::CommandBuffer cmdbuf, vk::CommandBuffer) const {
        // Transition each image once, even when several jobs read it or write
        // disjoint slices. Same-image copies must keep both sides in GENERAL.
        struct Use {
            VkImage image;
            VkImageAspectFlags aspects{};
            VkAccessFlags access{};
            RangedBarrierRange range{};
        };
        boost::container::static_vector<Use, 2 * Capacity> uses;
        const auto use = [&uses](VkImage image) -> Use& {
            for (Use& entry : uses) {
                if (entry.image == image) {
                    return entry;
                }
            }
            return uses.emplace_back(Use{.image = image});
        };
        for (const Job& job : jobs) {
            Use& src = use(job.src_image);
            Use& dst = use(job.dst_image);
            src.access |= VK_ACCESS_TRANSFER_READ_BIT;
            dst.access |= VK_ACCESS_TRANSFER_WRITE_BIT;
            for (size_t i = job.first; i < job.first + job.count; ++i) {
                const VkImageCopy& region = regions[i];
                src.aspects |= region.srcSubresource.aspectMask;
                dst.aspects |= region.dstSubresource.aspectMask;
                src.range.AddLayers(region.srcSubresource);
                dst.range.AddLayers(region.dstSubresource);
            }
        }
        boost::container::static_vector<VkImageMemoryBarrier, 2 * Capacity> barriers;
        for (const Use& entry : uses) {
            const VkImageLayout layout = entry.access == VK_ACCESS_TRANSFER_READ_BIT
                ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                : entry.access == VK_ACCESS_TRANSFER_WRITE_BIT
                    ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            barriers.push_back(VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = entry.access,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = entry.image,
                .subresourceRange = entry.range.SubresourceRange(entry.aspects),
            });
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, {}, {}, vk::Span(barriers.data(), barriers.size()));
        for (const Job& job : jobs) {
            const bool same = job.src_image == job.dst_image;
            cmdbuf.CopyImage(job.src_image,
                             same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             job.dst_image,
                             same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             vk::Span(regions.data() + job.first, job.count));
        }
        for (VkImageMemoryBarrier& barrier : barriers) {
            std::swap(barrier.oldLayout, barrier.newLayout);
            barrier.srcAccessMask = barrier.dstAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, {}, {}, vk::Span(barriers.data(), barriers.size()));
    }
};
} // namespace

void TextureCacheRuntime::CopyImage(Image& dst, Image& src,
                                    std::span<const VideoCommon::ImageCopy> copies) {
    if (BytesPerBlock(src.info.format) != BytesPerBlock(dst.info.format)) {
        // Vulkan image copies require size-compatible texel blocks. Reinterpret through a
        // buffer when their sizes differ, regardless of the host driver or image tiling.
        const VideoCommon::ReinterpretCopies reinterpret_copies =
            VideoCommon::MakeReinterpretCopies(dst, src, copies, resolution);
        if (!reinterpret_copies.empty()) {
            ReinterpretImage(dst, src, reinterpret_copies);
        }
        return;
    }
    const VkImageAspectFlags aspect_mask = dst.AspectMask();
    ASSERT(aspect_mask == src.AspectMask());
    if (copies.empty()) {
        return;
    }
    ImageCopyBatch batch;
    batch.jobs.push_back({dst.Handle(), src.Handle(), 0, copies.size()});
    batch.regions.reserve(copies.size());
    for (const VideoCommon::ImageCopy& copy : copies) {
        batch.regions.push_back(MakeImageCopy(copy, aspect_mask));
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.RecordBatch(std::move(batch));
}

void TextureCacheRuntime::CopyImageMSAA(Image& dst, Image& src,
                                        std::span<const VideoCommon::ImageCopy> copies) {
    const bool msaa_to_non_msaa = src.info.num_samples > 1 && dst.info.num_samples == 1;
    if (msaa_copy_pass) {
        return msaa_copy_pass->CopyImage(dst, src, copies, msaa_to_non_msaa);
    }
    UNIMPLEMENTED_MSG("Copying images with different samples is not supported.");
}

bool TextureCacheRuntime::CopyDepthToMSAAAlias(Image& dst, Image& src) {
    const VkImageAspectFlags aspect = dst.AspectMask();
    if (src.info.num_samples != 1 || dst.info.num_samples == 1 ||
        (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) == 0 || src.AspectMask() != aspect) {
        return false;
    }
    const bool is_rescaled = True(dst.flags & VideoCommon::ImageFlagBits::Rescaled);
    if (is_rescaled != True(src.flags & VideoCommon::ImageFlagBits::Rescaled)) {
        return false;
    }
    // Both images are at the same scale, so the MSAA sample grid still matches the 1x pixels.
    const uint32_t width = is_rescaled ? resolution.ScaleUp(dst.info.size.width) : dst.info.size.width;
    const uint32_t height =
        is_rescaled ? resolution.ScaleUp(dst.info.size.height) : dst.info.size.height;
    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(dst.info.num_samples);
    const VideoCommon::ImageCopy copy{
        .src_subresource = {},
        .dst_subresource = {},
        .src_offset = {},
        .dst_offset = {},
        .extent = {width >> samples_x, height >> samples_y, 1},
    };
    const bool copy_stencil = (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
                              device.IsExtShaderStencilExportSupported();
    TransitionImageLayout(dst);
    scheduler.RequestOutsideRenderPassOperationContext();
    const VkImageSubresourceRange range{
        .aspectMask = aspect,
        .baseMipLevel = 0,
        .levelCount = VK_REMAINING_MIP_LEVELS,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    constexpr VkPipelineStageFlags write_stages =
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    // The source was last written as a depth attachment, the copy reads it in a fragment shader.
    scheduler.Record([image = src.Handle(), range, write_stages](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(write_stages, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, barrier);
    });
    blit_image_helper.CopyToMSAADepth(render_pass_cache, dst.Handle(), dst.info.format,
                                      src.Handle(), dst.info.num_samples, std::span(&copy, 1),
                                      copy_stencil);
    // Later writes to the source must wait until the copy has read it.
    scheduler.Record([image = src.Handle(), range, write_stages](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, write_stages, 0, barrier);
    });
    return true;
}

StagingBufferRef TextureCacheRuntime::ZeroStagingBuffer(size_t size) {
    // A fill takes whole words: the smallest levels can need less
    size = Common::AlignUp(size, sizeof(uint32_t));
    const StagingBufferRef staging = staging_pool.Request(size, MemoryUsage::DeviceLocal);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([buffer = staging.buffer, offset = staging.offset,
                      size](vk::CommandBuffer cmdbuf) {
        cmdbuf.FillBuffer(buffer, offset, size, 0);
        const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               barrier);
    });
    return staging;
}

uint64_t TextureCacheRuntime::GetDeviceLocalMemory() const {
    return device.GetDeviceLocalMemory();
}

uint64_t TextureCacheRuntime::GetDeviceMemoryUsage() const {
    return memory_allocator.GetLastingMemoryUsage();
}

bool TextureCacheRuntime::CanReportMemoryUsage() const {
    return device.CanReportMemoryUsage();
}

bool TextureCacheRuntime::CanUploadMSAA(const Image& image) const noexcept {
    // Without shader stencil export only the depth of a depth-stencil image is uploaded.
    // Stencil-only images are not handled.
    const VkImageAspectFlags aspect = image.AspectMask();
    return (aspect & (VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT)) != 0;
}

VkImage TextureCacheRuntime::AcquireMsaaScratchImage(const VkImageCreateInfo& image_ci) {
    const MsaaScratchKey key{
        .format = image_ci.format,
        .type = image_ci.imageType,
        .width = image_ci.extent.width,
        .height = image_ci.extent.height,
        .depth = image_ci.extent.depth,
        .levels = image_ci.mipLevels,
        .layers = image_ci.arrayLayers,
        .usage = image_ci.usage,
        .flags = image_ci.flags,
    };
    for (size_t index = 0; index < msaa_scratch_images.size(); ++index)
    {
        MsaaScratchImage & scratch = msaa_scratch_images[index];
        if (scratch.key != key || !scheduler.IsFree(scratch.tick)) {
            continue;
        }
        scratch.tick = (std::numeric_limits<uint64_t>::max)();
        scratch.unused_frames = 0;
        msaa_scratch_last = index;
        return *scratch.image;
    }
    MsaaScratchImage scratch{
        .key = key,
        .image = memory_allocator.CreateImage(image_ci),
        .tick = (std::numeric_limits<uint64_t>::max)(),
        .unused_frames = 0,
    };
    const VkImage handle = *scratch.image;
    msaa_scratch_last = msaa_scratch_images.size();
    msaa_scratch_images.push_back(std::move(scratch));
    return handle;
}

const TextureCacheRuntime::TirColorScratch& TextureCacheRuntime::GetOrCreateTirColorScratch(
    VkImage color_image, VkFormat format, VkExtent2D extent, uint32_t layers,
    VkSampleCountFlagBits samples) {
    std::vector<TirColorScratch>& scratches = tir_color_scratch[color_image];
    for (const TirColorScratch& scratch : scratches) {
        if (scratch.format == format && scratch.samples == samples && scratch.layers == layers &&
            scratch.extent.width >= extent.width && scratch.extent.height >= extent.height) {
            return scratch;
        }
    }
    // Older framebuffers may still draw to the others
    TirColorScratch& scratch = scratches.emplace_back();
    scratch.image = memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    const VkImageSubresourceRange range{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = layers,
    };
    scratch.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *scratch.image,
        .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .components{},
        .subresourceRange = range,
    });
    scratch.format = format;
    scratch.extent = extent;
    scratch.layers = layers;
    scratch.samples = samples;
    // The render pass loads this image in the general layout; give it defined contents first.
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([image = *scratch.image, range](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier to_transfer{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, to_transfer);
        cmdbuf.ClearColorImage(image, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
        const VkImageMemoryBarrier to_attachment{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, to_attachment);
    });
    return scratch;
}

void TextureCacheRuntime::ReleaseTirColorScratch(VkImage color_image) {
    tir_color_scratch.erase(color_image);
}

void TextureCacheRuntime::ReleaseMsaaScratchImage(VkImage image) {
    if (msaa_scratch_last < msaa_scratch_images.size() &&
        *msaa_scratch_images[msaa_scratch_last].image == image)
    {
        msaa_scratch_images[msaa_scratch_last].tick = scheduler.CurrentTick();
        return;
    }

    for (MsaaScratchImage& scratch : msaa_scratch_images) {
        if (*scratch.image == image) {
            scratch.tick = scheduler.CurrentTick();
            return;
        }
    }
    UNREACHABLE();
}

void TextureCacheRuntime::TickFrame() {
    std::erase_if(dimensions_by_extent, [](const auto& item) { return item.second.expired(); });
    msaa_scratch_last = static_cast<size_t>(-1);
    // Retire completed views/framebuffers before their scratch images are evicted.
    blit_image_helper.TickFrame();
    static constexpr uint32_t MAX_UNUSED_SCRATCH_FRAMES = 60;
    std::erase_if(msaa_scratch_images, [this](MsaaScratchImage& scratch) {
        if (!scheduler.IsFree(scratch.tick)) {
            scratch.unused_frames = 0;
            return false;
        }
        return ++scratch.unused_frames > MAX_UNUSED_SCRATCH_FRAMES;
    });
    const size_t freed = std::erase_if(astc_scratches, [this](AstcScratch& scratch) {
        if (!scheduler.IsFree(scratch.tick)) {
            scratch.unused_frames = 0;
            return false;
        }
        return ++scratch.unused_frames > MAX_UNUSED_SCRATCH_FRAMES;
    });
    if (freed != 0) {
        CountAstcScratches();
    }
    // Device memory only: releasing it gives nothing back to the host heap, and trimming that
    // heap here (malloc_trim on Linux) would stall the GPU thread with the texture cache locked.
    temporary_buffers.TickFrame([this](uint64_t tick) { return scheduler.IsFree(tick); },
                                [](vk::Buffer&) {});
}

Image::Image(TextureCacheRuntime& runtime_, const ImageInfo& info_, GPUVAddr gpu_addr_,
             DAddr cpu_addr_, bool with_tiles)
    : VideoCommon::ImageBase(info_, gpu_addr_, cpu_addr_), scheduler{&runtime_.scheduler},
      runtime{&runtime_}, aspect_mask(ImageAspectMask(info.format)) {
    if (IsPixelFormatASTC(info.format) && !runtime->device.IsOptimalAstcSupported()) {
        switch (videoSettings.accelerate_astc) {
        case AstcDecodeMode::Gpu:
            if ((videoSettings.astc_recompression == AstcRecompression::Uncompressed &&
                 info.size.depth == 1) ||
                WillUseGpuBcnTranscode(runtime->device, info)) {
                flags |= VideoCommon::ImageFlagBits::AcceleratedUpload;
            }
            break;
        case AstcDecodeMode::CpuAsynchronous:
            flags |= VideoCommon::ImageFlagBits::AsynchronousDecode;
            break;
        default:
            break;
        }
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    }
    if (IsPixelFormatBCn(info.format) && !runtime->device.IsOptimalBcnSupported()) {
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    }
    const std::span<const VkFormat> formats = runtime->ViewFormats(info);
    if (with_tiles && False(flags & VideoCommon::ImageFlagBits::Converted)) {
        tiled_image = WithImageCreateInfo(
            runtime->device, info, formats, [this](const VkImageCreateInfo& image_ci) {
                return scheduler->GetTileMemory().CreateImage(image_ci, original_image);
            });
    }
    if (tiled_image) {
        tiles.emplace(info, tiled_image->layout);
        tiled_image->pages.resize(tiles->Count());
    } else {
        original_image = MakeImage(*runtime, info, formats);
    }
    if (runtime->device.HasDebuggingToolAttached()) {
        original_image.SetObjectNameEXT(VideoCommon::Name(*this).c_str());
    }
    current_image = *original_image;
    storage_image_views.resize(info.resources.levels);
    if (IsPixelFormatASTC(info.format) && !runtime->device.IsOptimalAstcSupported() &&
        videoSettings.astc_recompression == AstcRecompression::Uncompressed) {
        const vk::Device& device = runtime->device.GetLogical();
        for (int32_t level = 0; level < info.resources.levels; ++level) {
            storage_image_views[level] =
                MakeStorageView(device, level, *original_image, VK_FORMAT_R8G8B8A8_UNORM);
        }
    }
}

Image::Image(const VideoCommon::NullImageParams& params) : VideoCommon::ImageBase{params} {}

Image::~Image() {
    if (runtime) {
        // Drop the TIR scratch with its target, also so a reused handle starts clean.
        runtime->ReleaseTirColorScratch(*original_image);
        runtime->ReleaseTirColorScratch(*scaled_image);
    }
    if (tiled_image) {
        scheduler->GetTileMemory().Release(*tiled_image, scheduler->CurrentTick());
    }
}

void Image::BindTiles(std::span<const uint32_t> indices) {
    TileMemory& memory = scheduler->GetTileMemory();
    boost::container::small_vector<uint32_t, 64> added;
    for (const uint32_t index : indices) {
        if (memory.TakeBack(*tiled_image, index)) {
            continue;
        }
        bool has_memory = memory.AllocateTile(*tiled_image, index);
        if (!has_memory && !std::exchange(waited_for_tile_memory, true)) {
            // As for the other images: the staging pool holds most of the memory that can be freed
            // now. Once, to not wait again each time the image changes.
            runtime->staging_pool.ReleaseMemory();
            has_memory = memory.AllocateTile(*tiled_image, index);
        }
        if (has_memory) {
            added.push_back(index);
        } else {
            tiles->Remove(index);
        }
    }
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies =
        tiles->ClearCopies(added);
    const bool is_initialized = std::exchange(initialized, true);
    if (!is_initialized) {
        const boost::container::small_vector<VideoCommon::BufferImageCopy, 16> tail_copies =
            tiles->ClearTailCopies();
        copies.insert(copies.end(), tail_copies.begin(), tail_copies.end());
    }
    if (copies.empty()) {
        if (!is_initialized) {
            scheduler->RecordWithUploadBuffer(
                [barrier = InitialLayoutBarrier(current_image, aspect_mask)](
                    vk::CommandBuffer, vk::CommandBuffer upload_cmdbuf) {
                    upload_cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
                });
        }
        return;
    }
    // Looking for memory, above and here, can submit what is recorded so far
    const StagingBufferRef zeros = runtime->UploadStagingBuffer(tiled_image->layout.tile_bytes);
    std::ranges::fill(zeros.mapped_span, uint8_t{0});
    // The memory is there before all the commands of a submission: its zeros must be in the same
    // one, before them too
    for (const uint32_t index : added) {
        memory.Map(*tiled_image, index, tiles->At(index));
    }
    scheduler->RecordWithUploadBuffer(
        [buffer = zeros.buffer, image = current_image, aspect = aspect_mask, is_initialized,
         vk_copies = TransformBufferImageCopies(copies, zeros.offset, aspect_mask)](
            vk::CommandBuffer, vk::CommandBuffer upload_cmdbuf) {
            CopyBufferToImage(upload_cmdbuf, buffer, image, aspect, is_initialized, vk_copies);
        });
}

void Image::UnbindTiles(std::span<const uint32_t> indices) {
    for (const uint32_t index : indices) {
        scheduler->GetTileMemory().Unmap(*tiled_image, index, tiles->At(index),
                                         scheduler->CurrentTick());
    }
}

void Image::KeepTiles() {
    scheduler->GetTileMemory().KeepTiles(*tiled_image);
}

void Image::UploadMemory(VkBuffer buffer, VkDeviceSize offset,
                         std::span<const VideoCommon::BufferImageCopy> copies) {
    const bool is_rescaled = True(flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ScaleDown(true);
    }

    if (info.num_samples > 1) {
        const bool is_color = (aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
        const bool is_depth = (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        const bool is_stencil = (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        const bool copy_stencil = is_stencil && runtime->device.IsExtShaderStencilExportSupported();
        ASSERT(is_color || is_depth);

        VkImageCreateInfo scratch_ci = MakeMsaaScratchImageCreateInfo(
            runtime->device, info, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        VkImageAspectFlags scratch_aspect = aspect_mask;
        int32_t packed_depth_stencil_format = -1;
        if (is_depth && is_stencil) {
            scratch_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            switch (info.format) {
            case PixelFormat::D24_UNORM_S8_UINT:
                scratch_ci.format = VK_FORMAT_R32_UINT;
                packed_depth_stencil_format = 0;
                break;
            case PixelFormat::S8_UINT_D24_UNORM:
                scratch_ci.format = VK_FORMAT_R32_UINT;
                packed_depth_stencil_format = 1;
                break;
            case PixelFormat::D32_FLOAT_S8_UINT:
                scratch_ci.format = VK_FORMAT_R32G32_UINT;
                packed_depth_stencil_format = 2;
                break;
            default:
                UNREACHABLE();
            }
        }

        const VkImage scratch_image = runtime->AcquireMsaaScratchImage(scratch_ci);
        scheduler->RequestOutsideRenderPassOperationContext();
        boost::container::small_vector<VkBufferImageCopy, 16> vk_copies = TransformBufferImageCopies(copies, offset, scratch_aspect);
        scheduler->Record([src_buffer = buffer, scratch_image, scratch_aspect,
                           vk_copies = std::move(vk_copies)](vk::CommandBuffer cmdbuf) {
            CopyBufferToImage(cmdbuf, src_buffer, scratch_image, scratch_aspect, false, vk_copies);
        });

        // The render-pass based copy expects the destination in GENERAL. This also marks the
        // image initialized, but only after the runtime has committed to a real MSAA upload.
        runtime->TransitionImageLayout(*this);

        const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
        boost::container::small_vector<VideoCommon::ImageCopy, 16> image_copies;
        image_copies.reserve(copies.size());
        for (const VideoCommon::BufferImageCopy& copy : copies) {
            image_copies.push_back(VideoCommon::ImageCopy{
                .src_subresource = copy.image_subresource,
                .dst_subresource = copy.image_subresource,
                .src_offset = copy.image_offset,
                .dst_offset = {
                    copy.image_offset.x >> samples_x,
                    copy.image_offset.y >> samples_y,
                    copy.image_offset.z,
                },
                .extent = {
                    copy.image_extent.width >> samples_x,
                    copy.image_extent.height >> samples_y,
                    copy.image_extent.depth,
                },
            });
        }

        if (packed_depth_stencil_format >= 0) {
            runtime->blit_image_helper.CopyPackedDepthStencilToMSAA(
                runtime->render_pass_cache, Handle(), info.format, scratch_image,
                scratch_ci.format, info.num_samples, image_copies, packed_depth_stencil_format,
                copy_stencil);
        } else if (is_depth) {
            runtime->blit_image_helper.CopyToMSAADepth(runtime->render_pass_cache, Handle(),
                                                       info.format, scratch_image, info.num_samples,
                                                       image_copies, false);
        } else {
            runtime->blit_image_helper.CopyToMSAA(runtime->render_pass_cache, Handle(), info.format,
                                                  scratch_image, info.num_samples, image_copies);
        }
        runtime->ReleaseMsaaScratchImage(scratch_image);

        if (is_rescaled) {
            ScaleUp();
        }
        return;
    }

    scheduler->RequestOutsideRenderPassOperationContext();
    boost::container::small_vector<VkBufferImageCopy, 16> vk_copies = TransformBufferImageCopies(copies, offset, aspect_mask);
    const VkBuffer src_buffer = buffer;
    const VkImage vk_image = *original_image;
    const VkImageAspectFlags vk_aspect_mask = aspect_mask;
    const bool is_initialized = std::exchange(initialized, true);
    scheduler->Record([src_buffer, vk_image, vk_aspect_mask, is_initialized,
                       vk_copies = std::move(vk_copies)](vk::CommandBuffer cmdbuf) {
        CopyBufferToImage(cmdbuf, src_buffer, vk_image, vk_aspect_mask, is_initialized, vk_copies);
    });
    if (is_rescaled) {
        ScaleUp();
    }
}

bool Image::UploadSwizzledFromBuffer(VkBuffer buffer, VkDeviceSize offset) {
    if (!runtime || !runtime->bl2d_buffer_unswizzle_pass || offset % sizeof(uint32_t) != 0 ||
        guest_size_bytes > runtime->device.GetMaxStorageBufferRange() -
            std::min<VkDeviceSize>(runtime->device.GetMaxStorageBufferRange(),
                                   runtime->device.GetStorageBufferAlignment()) ||
        !BlockLinearUnswizzle2DBufferPass::IsSupported(*this)) {
        return false;
    }
    auto [linear_buffer, copies] =
        runtime->bl2d_buffer_unswizzle_pass->Unswizzle(*this, buffer, offset);
    const VkImage vk_image = *original_image;
    const VkImageAspectFlags vk_aspect_mask = aspect_mask;
    const bool was_initialized = std::exchange(initialized, true);
    scheduler->Record([linear_buffer, vk_image, vk_aspect_mask, was_initialized,
                       copies = std::move(copies)](vk::CommandBuffer cmdbuf) {
        CopyBufferToImage(cmdbuf, linear_buffer, vk_image, vk_aspect_mask, was_initialized, copies);
    });
    return true;
}

void Image::UploadMemory(const StagingBufferRef& map, std::span<const BufferImageCopy> copies) {
    UploadMemory(map.buffer, map.offset, copies);
}

void Image::DownloadMemory(VkBuffer buffer, size_t offset,
                           std::span<const VideoCommon::BufferImageCopy> copies) {
    std::array buffer_handles{
        buffer,
    };
    std::array buffer_offsets{
        offset,
    };
    DownloadMemory(buffer_handles, buffer_offsets, copies);
}

VkFormat Image::PackedDepthStencilHostFormat() const {
    if (info.num_samples != 1 || (info.format != PixelFormat::S8_UINT_D24_UNORM &&
                                  info.format != PixelFormat::D24_UNORM_S8_UINT)) {
        return VK_FORMAT_UNDEFINED;
    }
    const VkFormat format =
        MaxwellToVK::SurfaceFormat(runtime->device, FormatType::Optimal, false, info.format).format;
    return format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT
               ? format
               : VK_FORMAT_UNDEFINED;
}

bool Image::CanPackDepthStencil() const {
    return PackedDepthStencilHostFormat() != VK_FORMAT_UNDEFINED;
}

void Image::DownloadMemory(std::span<VkBuffer> buffers_span, std::span<size_t> offsets_span,
                           std::span<const VideoCommon::BufferImageCopy> copies) {
    if (copies.empty()) {
        return;
    }
    const bool is_rescaled = True(flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ScaleDown();
    }
    boost::container::small_vector<VkBuffer, 8> buffers_vector{};
    boost::container::small_vector<boost::container::small_vector<VkBufferImageCopy, 16>, 8>
        vk_copies;
    // Vulkan copies the depth and stencil aspects of D24S8 apart: depth as 32-bit words, stencil
    // as bytes. Written to the same offset, the stencil bytes overwrote the depth. Read both into
    // their own planes of a scratch buffer, pack them there into the guest's texels, then copy
    // the packed texels to every destination.
    const VkFormat packed_format = PackedDepthStencilHostFormat();
    StagingBufferRef scratch{};
    boost::container::small_vector<D24S8DownloadPlanes, 8> planes;
    boost::container::small_vector<VkBufferImageCopy, 16> packed_copies;
    if (packed_format != VK_FORMAT_UNDEFINED) {
        packed_copies = TransformBufferImageCopies(copies, 0, VK_IMAGE_ASPECT_DEPTH_BIT);
        const VkDeviceSize alignment =
            std::max<VkDeviceSize>(runtime->device.GetStorageBufferAlignment(), 4);
        VkDeviceSize size = 0;
        for (const VkBufferImageCopy& copy : packed_copies) {
            planes.push_back(SplitD24S8Download(copy, size, alignment));
            size = planes.back().End();
        }
        scratch = runtime->staging_pool.Request(size, MemoryUsage::DeviceLocal);
        buffers_vector.push_back(scratch.buffer);
        boost::container::small_vector<VkBufferImageCopy, 16>& regions = vk_copies.emplace_back();
        for (const D24S8DownloadPlanes& plane : planes) {
            for (VkBufferImageCopy copy : plane.copies) {
                copy.bufferOffset += scratch.offset;
                regions.push_back(copy);
            }
        }
    } else {
        for (size_t index = 0; index < buffers_span.size(); index++) {
            buffers_vector.emplace_back(buffers_span[index]);
            vk_copies.emplace_back(
                TransformBufferImageCopies(copies, offsets_span[index], aspect_mask));
        }
    }
    scheduler->RequestOutsideRenderPassOperationContext();
    scheduler->Record([buffers = std::move(buffers_vector), image = *original_image,
                       aspect_mask_ = aspect_mask,
                       vk_copies = std::move(vk_copies)](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier read_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = aspect_mask_,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, read_barrier);

        for (size_t index = 0; index < buffers.size(); index++) {
            cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[index],
                                     vk_copies[index]);
        }

        const VkMemoryBarrier memory_write_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        const VkImageMemoryBarrier image_write_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            // The restored image can be read immediately, including by attachment LOAD.
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = aspect_mask_,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, memory_write_barrier, nullptr, image_write_barrier);
    });
    if (packed_format != VK_FORMAT_UNDEFINED) {
        for (const D24S8DownloadPlanes& plane : planes) {
            runtime->depth_stencil_pack_pass->Pack(
                scratch.buffer, scratch.offset + plane.copies[0].bufferOffset,
                scratch.offset + plane.copies[1].bufferOffset, plane.texels,
                packed_format == VK_FORMAT_D32_SFLOAT_S8_UINT,
                info.format == PixelFormat::S8_UINT_D24_UNORM);
        }
        struct Scatter {
            VkBuffer buffer;
            boost::container::small_vector<VkBufferCopy, 8> copies;
        };
        boost::container::small_vector<Scatter, 2> destinations;
        for (size_t index = 0; index < buffers_span.size(); ++index) {
            Scatter& dst = destinations.emplace_back(Scatter{buffers_span[index], {}});
            for (size_t plane = 0; plane < planes.size(); ++plane) {
                AppendD24S8DownloadScatter(packed_copies[plane],
                                           scratch.offset + planes[plane].copies[0].bufferOffset,
                                           offsets_span[index], dst.copies);
            }
        }
        scheduler->RequestOutsideRenderPassOperationContext();
        scheduler->Record([src = scratch.buffer,
                           destinations = std::move(destinations)](vk::CommandBuffer cmdbuf) {
            for (const Scatter& dst : destinations) {
                cmdbuf.CopyBuffer(src, dst.buffer, dst.copies);
            }
            static constexpr VkMemoryBarrier COPIED{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                                 VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                   0, COPIED);
        });
    }
    if (is_rescaled) {
        ScaleUp(true);
    }
}

void Image::DownloadMemory(const StagingBufferRef& map, std::span<const BufferImageCopy> copies) {
    std::array buffers{
        map.buffer,
    };
    std::array offsets{
        static_cast<size_t>(map.offset),
    };
    DownloadMemory(buffers, offsets, copies);
}

VkImageView Image::StorageImageView(int32_t level) noexcept {
    vk::ImageView& view = storage_image_views[level];
    if (!view) {
        const MaxwellToVK::FormatInfo format_info =
            MaxwellToVK::SurfaceFormat(runtime->device, FormatType::Optimal, true, info.format);
        view =
            MakeStorageView(runtime->device.GetLogical(), level, current_image, format_info.format);
    }
    return *view;
}

bool Image::IsRescaled() const noexcept {
    return True(flags & ImageFlagBits::Rescaled);
}

bool Image::ScaleUp(bool ignore) {
    const Settings::ResolutionScalingInfo& resolution = runtime->resolution;
    if (!resolution.active) {
        return false;
    }
    if (True(flags & ImageFlagBits::Rescaled)) {
        return false;
    }
    ASSERT(info.type != ImageType::Linear);
    flags |= ImageFlagBits::Rescaled;
    has_scaled = true;
    if (!scaled_image) {
        scaled_image = MakeImage(*runtime, VideoCommon::ScaledImageInfo(info, resolution),
                                 runtime->ViewFormats(info));
        // The scale helper renders into the new image through a render pass that loads it
        RecordInitialLayout(*scheduler, *scaled_image, ImageAspectMask(info.format));
        ignore = false;
    }
    current_image = *scaled_image;
    if (ScaleTrace::Active()) ScaleTrace::output << "SCALEUP " << *original_image << ' ' << *scaled_image
                                                 << " guest=" << std::hex << gpu_addr << std::dec << " native=" << info.size.width << 'x' << info.size.height << " ignore=" << ignore << '\n';
    if (ignore) {
        return true;
    }
    if (aspect_mask == 0) {
        aspect_mask = ImageAspectMask(info.format);
    }
    if (NeedsScaleHelper()) {
        return BlitScaleHelper(true);
    } else {
        BlitScale(*scheduler, *original_image, *scaled_image, info, aspect_mask, resolution);
    }
    return true;
}

bool Image::ScaleDown(bool ignore) {
    const Settings::ResolutionScalingInfo& resolution = runtime->resolution;
    if (!resolution.active) {
        return false;
    }
    if (False(flags & ImageFlagBits::Rescaled)) {
        return false;
    }
    ASSERT(info.type != ImageType::Linear);
    flags &= ~ImageFlagBits::Rescaled;
    current_image = *original_image;
    if (ScaleTrace::Active()) ScaleTrace::output << "SCALEDOWN " << *scaled_image << ' ' << *original_image
                                                 << " guest=" << std::hex << gpu_addr << std::dec << " native=" << info.size.width << 'x' << info.size.height << " ignore=" << ignore << '\n';
    if (ignore) {
        return true;
    }
    if (aspect_mask == 0) {
        aspect_mask = ImageAspectMask(info.format);
    }
    if (NeedsScaleHelper()) {
        return BlitScaleHelper(false);
    } else {
        BlitScale(*scheduler, *scaled_image, *original_image, info, aspect_mask, resolution, false);
    }
    return true;
}

Image Image::AllowAllViewFormats()
{
    Image old{VideoCommon::NullImageParams{}};
    old.runtime = runtime;
    old.original_image = std::move(original_image);
    old.scaled_image = std::move(scaled_image);
    old.storage_image_views = std::move(storage_image_views);
    old.original_helper_targets = std::move(original_helper_targets);
    old.scaled_helper_targets = std::move(scaled_helper_targets);

    info.all_view_formats = true;
    storage_image_views.resize(info.resources.levels);
    original_image = CloneStorage(*old.original_image, info, initialized);
    current_image = *original_image;
    if (old.scaled_image)
    {
        scaled_image = CloneStorage(*old.scaled_image,
                                    VideoCommon::ScaledImageInfo(info, runtime->resolution), true);
        current_image = IsRescaled() ? *scaled_image : *original_image;
    }
    return old;
}

vk::Image Image::CloneStorage(VkImage source, const ImageInfo & storage_info, bool has_contents)
{
    vk::Image clone = MakeImage(*runtime, storage_info, runtime->ViewFormats(storage_info));
    if (!has_contents)
    {
        return clone;
    }
    const VkImageCreateInfo image_ci = MakeImageCreateInfo(runtime->device, storage_info);
    ImageCopyBatch batch;
    batch.jobs.push_back({*clone, source, 0, image_ci.mipLevels});
    for (uint32_t level = 0; level < image_ci.mipLevels; ++level)
    {
        const VkImageSubresourceLayers layers{aspect_mask, level, 0, image_ci.arrayLayers};
        batch.regions.push_back(VkImageCopy{
            .srcSubresource = layers,
            .srcOffset = {},
            .dstSubresource = layers,
            .dstOffset = {},
            .extent = {std::max(1U, image_ci.extent.width >> level),
                       std::max(1U, image_ci.extent.height >> level), 1},
        });
    }
    RecordInitialLayout(*scheduler, *clone, aspect_mask);
    scheduler->RecordBatch(std::move(batch));
    return clone;
}

int32_t Image::CurrentLevels() const {
    if (True(flags & ImageFlagBits::Rescaled)) {
        return VideoCommon::ScaledImageInfo(info, runtime->resolution).resources.levels;
    }
    return info.resources.levels;
}

bool Image::BlitScaleHelper(bool scale_up) {
    using namespace VideoCommon;
    static constexpr VideoCommon::IR::BlitOperation BLIT_OPERATION = VideoCommon::IR::BlitOperation::SrcCopy;
    const bool is_color{aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT};
    const bool has_depth{(aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0};
    if (!is_color && !has_depth) {
        current_image = scale_up ? *original_image : *scaled_image;
        flags = scale_up ? flags & ~ImageFlagBits::Rescaled : flags | ImageFlagBits::Rescaled;
        LOG_ERROR(Render_Vulkan, "Device does not support scaling format {}", info.format);
        return false;
    }
    const bool is_bilinear{is_color && !IsPixelFormatInteger(info.format)};
    const VideoCommon::IR::BlitFilter filter = is_bilinear ? VideoCommon::IR::BlitFilter::Bilinear
                                    : VideoCommon::IR::BlitFilter::Point;

    const bool is_2d = info.type == ImageType::e2D;
    const Settings::ResolutionScalingInfo& resolution = runtime->resolution;
    const Extent2D native_size{info.size.width, info.size.height};
    const Extent2D scaled_size{
        .width = resolution.ScaleUp(info.size.width),
        .height = is_2d ? resolution.ScaleUp(info.size.height) : info.size.height,
    };
    const Extent2D src_size = scale_up ? native_size : scaled_size;
    const Extent2D dst_size = scale_up ? scaled_size : native_size;
    const VkImage src_image = scale_up ? *original_image : *scaled_image;
    const VkImage dst_image = scale_up ? *scaled_image : *original_image;
    std::vector<ScaleHelperTarget>& src_targets = scale_up ? original_helper_targets : scaled_helper_targets;
    std::vector<ScaleHelperTarget>& dst_targets = scale_up ? scaled_helper_targets : original_helper_targets;

    const int32_t num_levels = ScaledImageInfo(info, resolution).resources.levels;
    for (int32_t layer = 0; layer < info.resources.layers; ++layer) {
        for (int32_t level = 0; level < num_levels; ++level) {
            const Region2D src_region = LevelRegion(src_size, level);
            const Region2D dst_region = LevelRegion(dst_size, level);
            ImageView& src_view = *HelperTarget(src_targets, src_image, layer, level).view;
            ScaleHelperTarget& dst = HelperTarget(dst_targets, dst_image, layer, level);
            if (!dst.framebuffer) {
                const VkExtent2D extent{
                    .width = static_cast<uint32_t>(dst_region.end.x),
                    .height = static_cast<uint32_t>(dst_region.end.y),
                };
                ImageView* const dst_view = dst.view.get();
                dst.framebuffer = std::make_unique<Framebuffer>(
                    *runtime, is_color ? dst_view : nullptr, is_color ? nullptr : dst_view, extent,
                    scale_up);
            }
            if (is_color) {
                runtime->blit_image_helper.BlitColor(
                    dst.framebuffer.get(), src_view.Handle(Shader::TextureType::Color2D),
                    dst_region, src_region, filter, BLIT_OPERATION);
            } else {
                const VkImageView src_stencil_view =
                    (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 ? src_view.StencilView()
                                                                     : VK_NULL_HANDLE;
                runtime->blit_image_helper.BlitDepthStencil(
                    dst.framebuffer.get(), src_view.DepthView(), src_stencil_view, dst_region,
                    src_region, filter, BLIT_OPERATION);
            }
        }
    }
    return true;
}

Image::ScaleHelperTarget& Image::HelperTarget(std::vector<ScaleHelperTarget>& targets,
                                              VkImage image, int32_t layer, int32_t level) {
    const int32_t num_levels = info.resources.levels;
    targets.resize(static_cast<size_t>(info.resources.layers * num_levels));
    ScaleHelperTarget& target = targets[static_cast<size_t>(layer * num_levels + level)];
    if (!target.view) {
        const SubresourceRange range{
            .base = {.level = level, .layer = layer},
            .extent = {.levels = 1, .layers = 1},
        };
        const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2D, info.format,
                                                   range);
        target.view = std::make_unique<ImageView>(*runtime, view_info, VideoCommon::NULL_IMAGE_ID,
                                                  *this, image);
    }
    return target;
}

bool Image::NeedsScaleHelper() const {
    const Device& device = runtime->device;
    const bool needs_msaa_helper = info.num_samples > 1 && device.CantBlitMSAA();
    if (needs_msaa_helper) {
        return true;
    }
    static constexpr FormatType OPTIMAL_FORMAT = FormatType::Optimal;
    const VkFormat vk_format =
        MaxwellToVK::SurfaceFormat(device, OPTIMAL_FORMAT, false, info.format).format;
    const VkFormatFeatureFlags blit_usage = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const bool needs_blit_helper = !device.IsFormatSupported(vk_format, blit_usage, OPTIMAL_FORMAT);
    return needs_blit_helper;
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info,
                     ImageId image_id_, Image& image)
    : ImageView{runtime, info, image_id_, image, image.Handle()} {}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info,
                     ImageId image_id_, Image& image, VkImage handle)
    : VideoCommon::ImageViewBase{info, image.info, image_id_, image.gpu_addr},
      device{&runtime.device}, image_handle{handle},
      samples(ConvertSampleCount(runtime.device, image.info.num_samples)) {
    using Shader::TextureType;

    range = VideoCommon::ClampLevels(range, image.CurrentLevels());
    const VkImageAspectFlags aspect_mask = ImageViewAspectMask(info);
    std::array<SwizzleSource, 4> swizzle{
        SwizzleSource::R,
        SwizzleSource::G,
        SwizzleSource::B,
        SwizzleSource::A,
    };
    if (!info.IsRenderTarget()) {
        swizzle = info.Swizzle();
        TryTransformSwizzleIfNeeded(format, swizzle, device->MustEmulateBGR565(),
                                    !device->IsExt4444FormatsSupported());
        if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
            std::ranges::transform(swizzle, swizzle.begin(), ConvertGreenRed);
        }
    }
    const MaxwellToVK::FormatInfo format_info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    // A swizzle naming the values of the channels the format lacks reads like the identity
    const size_t num_channels = NumColorChannels(format_info.format);
    identity_swizzle = true;
    for (size_t component = 0; component < swizzle.size(); ++component) {
        const Tegra::Texture::SwizzleSource own = static_cast<SwizzleSource>(static_cast<uint32_t>(SwizzleSource::R) + component);
        const Tegra::Texture::SwizzleSource lacked = component == 3 ? SwizzleSource::OneFloat : SwizzleSource::Zero;
        identity_swizzle &= swizzle[component] == own ||
                            (component >= num_channels && swizzle[component] == lacked);
    }
    // Maxwell TICs encode BGRA8/BGRX8 as A8B8G8R8_UNORM with a B/G/R/* swizzle. Vulkan storage
    // image views require an identity component mapping, so preserve the R/B swap through
    // B8G8R8A8_UNORM for typeless formatted image loads/stores when the device and backing image
    // support it. The backing image is only created with a mutable format when the device has
    // image format lists (Vulkan 1.2 or VK_KHR_image_format_list); without it the view is invalid.
    typeless_storage_format = format;
    if (!info.IsRenderTarget() && device->IsKhrImageFormatListSupported() &&
        format == PixelFormat::A8B8G8R8_UNORM &&
        swizzle[0] == SwizzleSource::B && swizzle[1] == SwizzleSource::G &&
        swizzle[2] == SwizzleSource::R &&
        (swizzle[3] == SwizzleSource::A || swizzle[3] == SwizzleSource::OneFloat ||
         swizzle[3] == SwizzleSource::Zero) &&
        VideoCore::Surface::IsViewCompatible(image.info.format, PixelFormat::B8G8R8A8_UNORM, false,
                                             true) &&
        device->IsFormatSupported(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                  FormatType::Optimal)) {
        typeless_storage_format = PixelFormat::B8G8R8A8_UNORM;
    }
    const VkImageViewUsageCreateInfo image_view_usage{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        // A compatible view format may support usages that the backing image
        // was not created with. Restrict the view to the image's actual usages.
        .usage = ImageUsageFlags(*device, format_info, format, samples) &
                 MakeImageCreateInfo(*device, image.info).usage,
    };
    const VkImageViewCreateInfo create_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &image_view_usage,
        .flags = 0,
        .image = image_handle,
        .viewType = VkImageViewType{},
        .format = format_info.format,
        .components{
            .r = ComponentSwizzle(swizzle[0]),
            .g = ComponentSwizzle(swizzle[1]),
            .b = ComponentSwizzle(swizzle[2]),
            .a = ComponentSwizzle(swizzle[3]),
        },
        .subresourceRange = MakeSubresourceRange(aspect_mask, range),
    };
    const auto create = [&](TextureType tex_type, std::optional<uint32_t> num_layers) {
        VkImageViewCreateInfo ci{create_info};
        ci.viewType = ImageViewType(tex_type);
        if (num_layers) {
            ci.subresourceRange.layerCount = *num_layers;
        }
        vk::ImageView handle = device->GetLogical().CreateImageView(ci);
        if (device->HasDebuggingToolAttached()) {
            handle.SetObjectNameEXT(VideoCommon::Name(*this, gpu_addr).c_str());
        }
        image_views[static_cast<size_t>(tex_type)] = std::move(handle);
    };
    switch (info.type) {
    case VideoCommon::ImageViewType::e1D:
    case VideoCommon::ImageViewType::e1DArray:
        create(TextureType::Color1D, 1);
        create(TextureType::ColorArray1D, std::nullopt);
        render_target = Handle(TextureType::ColorArray1D);
        break;
    case VideoCommon::ImageViewType::e2D:
    case VideoCommon::ImageViewType::e2DArray:
    case VideoCommon::ImageViewType::Rect:
        create(TextureType::Color2D, 1);
        create(TextureType::ColorArray2D, std::nullopt);
        render_target = Handle(Shader::TextureType::ColorArray2D);
        break;
    case VideoCommon::ImageViewType::e3D:
        create(TextureType::Color3D, std::nullopt);
        render_target = Handle(Shader::TextureType::Color3D);
        break;
    case VideoCommon::ImageViewType::Cube:
    case VideoCommon::ImageViewType::CubeArray:
        create(TextureType::ColorCube, 6);
        create(TextureType::ColorArrayCube, std::nullopt);
        break;
    case VideoCommon::ImageViewType::Buffer:
        ASSERT(false);
        break;
    }
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info,
                     ImageId image_id_, Image& image, const SlotVector<Image>& slot_imgs)
    : ImageView{runtime, info, image_id_, image} {
    slot_images = &slot_imgs;
}

ImageView::ImageView(TextureCacheRuntime&, const VideoCommon::ImageInfo& info,
                     const VideoCommon::ImageViewInfo& view_info, GPUVAddr gpu_addr_)
    : VideoCommon::ImageViewBase{info, view_info, gpu_addr_},
      buffer_size{VideoCommon::CalculateGuestSizeInBytes(info)} {}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::NullImageViewParams& params)
    : VideoCommon::ImageViewBase{params}, device{&runtime.device} {
    if (device->HasNullDescriptor()) {
        return;
    }

    null_runtime = &runtime;
    // These dedicated tiny images must retain cube compatibility even when the
    // generic guest-image allocator disables that flag as a driver workaround.
    for (size_t i = 0; i < NullImage::Count; ++i)
        null_images[i] = runtime.memory_allocator.CreateImage(NullImage::ImageInfo(i));
    for (size_t i = 0; i < Shader::NUM_TEXTURE_TYPES; ++i) {
        const Shader::TextureType type = static_cast<Shader::TextureType>(i);
        if (type == Shader::TextureType::Buffer) continue;
        image_views[i] = device->GetLogical().CreateImageView(
            NullImage::ViewInfo(type, *null_images[NullImage::Index(type)]));
    }
    // No single backing image represents every dimension. The generic lazy
    // view factory must not try to reinterpret these sampled-only placeholders.
    image_handle = VK_NULL_HANDLE;
    const std::array<VkImage, NullImage::Count> images{
        *null_images[0], *null_images[1], *null_images[2]};
    runtime.scheduler.RequestOutsideRenderPassOperationContext();
    runtime.scheduler.Record([images](vk::CommandBuffer cmdbuf) {
        NullImage::Initialize(cmdbuf, images);
    });
}

ImageView::~ImageView() = default;

ImageView& ImageView::operator=(ImageView&& other) noexcept {
    if (this != &other) {
        // Release all old views before replacing their backing images.
        std::destroy_at(this);
        std::construct_at(this, std::move(other));
    }
    return *this;
}

// A size query can refer to the current color attachment. Give it independent
// storage with the same extent so the descriptor never aliases an attachment.
// The shader cannot read pixels through this binding, so no texel copy is needed.
VkImageView ImageView::DimensionsView(TextureCacheRuntime& runtime) {
    if (!image_id || type != VideoCommon::ImageViewType::e2D || range.base.level != 0 ||
        range.extent.levels != 1 || samples != VK_SAMPLE_COUNT_1_BIT ||
        True(flags & VideoCommon::ImageViewFlagBits::Slice)) {
        return Handle(Shader::TextureType::Color2D);
    }
    if (!storage_views) {
        storage_views = std::make_unique<StorageViews>();
    }
    if (storage_views->dimensions) {
        return *storage_views->dimensions->view;
    }
    const bool scaled = IsRescaled();
    const VkExtent3D extent{scaled ? runtime.resolution.ScaleUp(size.width) : size.width,
                            scaled ? runtime.resolution.ScaleUp(size.height) : size.height, 1};
    const uint64_t key = (uint64_t{extent.width} << 32) | extent.height;
    std::weak_ptr<TextureCacheRuntime::DimensionsStorage>& cached = runtime.dimensions_by_extent[key];
    if (std::shared_ptr<TextureCacheRuntime::DimensionsStorage> existing = cached.lock()) {
        storage_views->dimensions = std::move(existing);
        return *storage_views->dimensions->view;
    }
    const std::shared_ptr<TextureCacheRuntime::DimensionsStorage> storage =
        std::make_shared<TextureCacheRuntime::DimensionsStorage>();
    storage->image = runtime.memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UNORM,
        .extent = extent,
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    });
    const VkImage image = *storage->image;
    storage->bytes = device->GetLogical().GetImageMemoryRequirements(image).size;
    constexpr VkImageSubresourceRange subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    storage->view = device->GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8_UNORM,
        .subresourceRange = subresource,
    });
    runtime.scheduler.RequestOutsideRenderPassOperationContext();
    runtime.scheduler.Record([image, subresource](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = subresource,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, barrier);
    });
    cached = storage;
    storage_views->dimensions = storage;
    return *storage->view;
}

VkImageView ImageView::DepthView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (depth_view) {
        return *depth_view;
    }
    const MaxwellToVK::FormatInfo& info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    depth_view = MakeView(info.format, VK_IMAGE_ASPECT_DEPTH_BIT);
    return *depth_view;
}

VkImageView ImageView::StencilView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (stencil_view) {
        return *stencil_view;
    }
    const MaxwellToVK::FormatInfo& info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    stencil_view = MakeView(info.format, VK_IMAGE_ASPECT_STENCIL_BIT);
    return *stencil_view;
}

VkImageView ImageView::ColorView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (color_view) {
        return *color_view;
    }
    color_view = MakeView(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    return *color_view;
}

VkImageView ImageView::StorageView(Shader::TextureType texture_type,
                                   Shader::ImageFormat image_format) {
    if (null_runtime) {
        const VkFormat vk_format = image_format == Shader::ImageFormat::Typeless
                                       ? NullImage::Format : Format(image_format);
        const uint64_t key = (static_cast<uint64_t>(vk_format) << 32) | static_cast<uint32_t>(texture_type);
        NullStorageImage& resource = null_storage_images[key];
        if (!resource.view) {
            const size_t index = NullImage::Index(texture_type);
            VkImageCreateInfo ci = NullImage::ImageInfo(index);
            ci.format = vk_format;
            ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
            NullStorageImage candidate;
            candidate.image = null_runtime->memory_allocator.CreateImage(ci);
            VkImageViewCreateInfo view_ci = NullImage::ViewInfo(texture_type, *candidate.image);
            view_ci.format = vk_format;
            candidate.view = device->GetLogical().CreateImageView(view_ci);
            const VkImage image = *candidate.image;
            null_runtime->scheduler.RequestOutsideRenderPassOperationContext();
            null_runtime->scheduler.Record([image, index](vk::CommandBuffer cmdbuf) {
                NullImage::Initialize(cmdbuf, std::array{image}, std::array{index});
            });
            resource = std::move(candidate);
        }
        return *resource.view;
    }
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    const VkFormat view_format = StorageFormat(image_format);
    if (!storage_views) {
        storage_views = std::make_unique<StorageViews>();
    }
    // Cache views by format and texture type.
    const uint64_t key = (static_cast<uint64_t>(view_format) << 32) | static_cast<uint32_t>(texture_type);
    vk::ImageView& view = storage_views->by_format[key];
    if (!view) {
        view = MakeView(view_format, VK_IMAGE_ASPECT_COLOR_BIT, texture_type,
                        VK_IMAGE_USAGE_STORAGE_BIT);
    }
    return *view;
}

VkFormat ImageView::StorageFormat(Shader::ImageFormat image_format) const
{
    // A typed view must have the texel size of the image to be view compatible. Games can bind an
    // image of another size than the shader's load or store (Civilization VII binds an
    // A2B10G10R10 image to a 64-bit load): the view then takes the image format.
    if (image_format != Shader::ImageFormat::Typeless &&
        BytesPerTexel(image_format) != VideoCore::Surface::BytesPerBlock(format))
    {
        image_format = Shader::ImageFormat::Typeless;
    }
    return image_format == Shader::ImageFormat::Typeless
               ? MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, false,
                                            typeless_storage_format)
                     .format
               : Format(image_format);
}

bool ImageView::IsRescaled() const noexcept {
    if (!slot_images) {
        return false;
    }
    const Common::SlotVector<Image>& slots = *slot_images;
    const Image& src_image = slots[image_id];
    return src_image.IsRescaled();
}

vk::ImageView ImageView::MakeView(VkFormat vk_format, VkImageAspectFlags aspect_mask,
                                std::optional<Shader::TextureType> texture_type,
                                VkImageUsageFlags usage) {
    VkImageSubresourceRange subresource_range = MakeSubresourceRange(aspect_mask, range);
    if (texture_type == Shader::TextureType::Color1D ||
        texture_type == Shader::TextureType::Color2D) {
        subresource_range.layerCount = 1;
    } else if (texture_type == Shader::TextureType::ColorCube) {
        subresource_range.layerCount = 6;
    }
    const VkImageViewUsageCreateInfo view_usage{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .usage = usage,
    };
    return device->GetLogical().CreateImageView({
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = usage ? &view_usage : nullptr,
        .flags = 0,
        .image = image_handle,
        .viewType = texture_type ? ImageViewType(*texture_type) : ImageViewType(type),
        .format = vk_format,
        .components{
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange = subresource_range,
    });
}

Sampler::Sampler(TextureCacheRuntime& runtime, const VideoCommon::SamplerInfo& info_)
    : device{&runtime.device}, info{info_},
      has_integer_variant{info.mag_filter == TextureFilter::Linear ||
                          info.min_filter == TextureFilter::Linear ||
                          info.mipmap_filter == TextureMipmapFilter::Linear ||
                          info.wrap_u == WrapMode::Border || info.wrap_v == WrapMode::Border ||
                          info.wrap_p == WrapMode::Border} {
    // Some games have samplers with garbage. Sanitize them here.
    const float max_anisotropy = std::clamp(info.max_anisotropy, 1.0f, 16.0f);
    sampler = Create(max_anisotropy, false);

    const float max_anisotropy_default = static_cast<float>(info.guest_anisotropy);
    if (max_anisotropy > max_anisotropy_default) {
        sampler_default_anisotropy = Create(max_anisotropy_default, false);
    }
}

VkSampler Sampler::IntegerHandle() {
    if (!sampler_integer) {
        sampler_integer = Create(1.0f, true);
    }
    return *sampler_integer;
}

vk::Sampler Sampler::Create(float max_anisotropy, bool integer) const {
    const bool arbitrary_borders = device->IsExtCustomBorderColorSupported();
    const std::array<float, 4> color = info.border_color;

    const VkSamplerCustomBorderColorCreateInfoEXT border_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
        .pNext = nullptr,
        .customBorderColor = Common::BitCast<VkClearColorValue>(color),
        .format = VK_FORMAT_UNDEFINED,
    };
    const void* pnext = nullptr;
    if (arbitrary_borders) {
        pnext = &border_ci;
    }
    const VkSamplerReductionModeCreateInfoEXT reduction_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO_EXT,
        .pNext = pnext,
        .reductionMode = MaxwellToVK::SamplerReduction(info.reduction_filter),
    };
    if (device->IsExtSamplerFilterMinmaxSupported()) {
        pnext = &reduction_ci;
    } else if (reduction_ci.reductionMode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE_EXT) {
        LOG_WARNING(Render_Vulkan, "VK_EXT_sampler_filter_minmax is required");
    }
    const TextureFilter mag_filter = integer ? TextureFilter::Nearest : info.mag_filter;
    const TextureFilter min_filter = integer ? TextureFilter::Nearest : info.min_filter;
    // The guest stores the border of an integer texture as integers: a custom color keeps its bits
    VkBorderColor border_color;
    if (integer) {
        border_color = arbitrary_borders
                           ? VK_BORDER_COLOR_INT_CUSTOM_EXT
                           : ConvertIntegerBorderColor(Common::BitCast<std::array<uint32_t, 4>>(color));
    } else {
        border_color =
            arbitrary_borders ? VK_BORDER_COLOR_FLOAT_CUSTOM_EXT : ConvertBorderColor(color);
    }
    return device->GetLogical().CreateSampler(VkSamplerCreateInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = pnext,
        .flags = 0,
        .magFilter = MaxwellToVK::Sampler::Filter(mag_filter),
        .minFilter = MaxwellToVK::Sampler::Filter(min_filter),
        .mipmapMode = integer ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                              : MaxwellToVK::Sampler::MipmapMode(info.mipmap_filter),
        .addressModeU = MaxwellToVK::Sampler::WrapMode(*device, info.wrap_u, mag_filter),
        .addressModeV = MaxwellToVK::Sampler::WrapMode(*device, info.wrap_v, mag_filter),
        .addressModeW = MaxwellToVK::Sampler::WrapMode(*device, info.wrap_p, mag_filter),
        .mipLodBias = info.lod_bias,
        .anisotropyEnable = static_cast<VkBool32>(max_anisotropy > 1.0f ? VK_TRUE : VK_FALSE),
        .maxAnisotropy = max_anisotropy,
        .compareEnable = info.depth_compare_enabled ? VK_TRUE : VK_FALSE,
        .compareOp = MaxwellToVK::Sampler::DepthCompareFunction(info.depth_compare_func),
        .minLod = info.min_lod,
        .maxLod = info.max_lod,
        .borderColor = border_color,
        .unnormalizedCoordinates = VK_FALSE,
    });
}

Framebuffer::Framebuffer(TextureCacheRuntime& runtime, std::span<ImageView*, NUM_RT> color_buffers,
                         ImageView* depth_buffer, const VideoCommon::RenderTargets& key)
    : render_area{VkExtent2D{
          .width = key.size.width,
          .height = key.size.height,
      }} {
    CreateFramebuffer(runtime, color_buffers, depth_buffer, key.is_rescaled);
    if (runtime.device.HasDebuggingToolAttached()) {
        framebuffer.SetObjectNameEXT(VideoCommon::Name(key).c_str());
    }
}

Framebuffer::Framebuffer(TextureCacheRuntime& runtime, ImageView* color_buffer,
                         ImageView* depth_buffer, VkExtent2D extent, bool is_rescaled_)
    : render_area{extent} {
    std::array<ImageView*, NUM_RT> color_buffers{color_buffer};
    CreateFramebuffer(runtime, color_buffers, depth_buffer, is_rescaled_);
}

Framebuffer::~Framebuffer() = default;

Framebuffer& Framebuffer::operator=(Framebuffer&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Default member assignment would release scratch images before the old
    // framebuffers that reference them. Destroy the complete owner in order.
    std::destroy_at(this);
    return *std::construct_at(this, std::move(other));
}

void Framebuffer::CreateFramebuffer(TextureCacheRuntime& runtime,
                                    std::span<ImageView*, NUM_RT> color_buffers,
                                    ImageView* depth_buffer, bool is_rescaled_) {
    boost::container::small_vector<VkImageView, NUM_RT + 1> attachments;
    RenderPassKey renderpass_key{};
    int32_t num_layers = 1;

    is_rescaled = is_rescaled_;
    const Settings::ResolutionScalingInfo& resolution = runtime.resolution;

    uint32_t width = std::numeric_limits<uint32_t>::max();
    uint32_t height = std::numeric_limits<uint32_t>::max();
    std::array<VkImage, NUM_RT> color_images{};
    std::array<VkImageSubresourceRange, NUM_RT> color_ranges{};
    for (size_t index = 0; index < NUM_RT; ++index) {
        const ImageView* const color_buffer = color_buffers[index];
        if (!color_buffer) {
            renderpass_key.color_formats[index] = PixelFormat::Invalid;
            continue;
        }
        width = std::min(width, is_rescaled ? resolution.ScaleUp(color_buffer->size.width)
                                            : color_buffer->size.width);
        height = std::min(height, is_rescaled ? resolution.ScaleUp(color_buffer->size.height)
                                              : color_buffer->size.height);
        attachments.push_back(color_buffer->RenderTarget());
        renderpass_key.color_formats[index] = color_buffer->format;
        num_color_attachments = static_cast<uint32_t>(index + 1);
        num_layers = std::max(num_layers, color_buffer->range.extent.layers);
        images[num_images] = color_buffer->ImageHandle();
        color_images[index] = images[num_images];
        // Use the selected view range here. Barrier ranges normalize 3D slices to layer 0.
        color_ranges[index] =
            MakeSubresourceRange(ImageAspectMask(color_buffer->format), color_buffer->range);
        image_ranges[num_images] = MakeSubresourceRange(color_buffer);
        rt_map[index] = num_images;
        samples = color_buffer->Samples();
        ++num_images;
    }
    color_attachment_alias_masks = MoltenVK::ColorAttachmentAliasMasks(
        runtime.device.GetDriverID(), color_images, color_ranges);
    for (size_t slot = 0; slot < NUM_RT; ++slot) {
        if (color_attachment_alias_masks[slot] != 0) {
            duplicate_color_attachment_mask |= 1U << slot;
        }
    }
    const size_t num_colors = attachments.size();
    if (depth_buffer) {
        width = std::min(width, is_rescaled ? resolution.ScaleUp(depth_buffer->size.width)
                                            : depth_buffer->size.width);
        height = std::min(height, is_rescaled ? resolution.ScaleUp(depth_buffer->size.height)
                                              : depth_buffer->size.height);
        attachments.push_back(depth_buffer->RenderTarget());
        renderpass_key.depth_format = depth_buffer->format;
        num_layers = std::max(num_layers, depth_buffer->range.extent.layers);
        images[num_images] = depth_buffer->ImageHandle();
        const VkImageSubresourceRange subresource_range = MakeSubresourceRange(depth_buffer);
        image_ranges[num_images] = subresource_range;
        samples = depth_buffer->Samples();
        ++num_images;
        has_depth = (subresource_range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        has_stencil = (subresource_range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    } else {
        renderpass_key.depth_format = PixelFormat::Invalid;
    }
    // TIR: the raster/depth image has multiple samples, but every color target is 1x.
    const bool mixed_samples = depth_buffer && depth_buffer->Samples() != VK_SAMPLE_COUNT_1_BIT &&
        num_colors > 0 &&
        std::ranges::all_of(color_buffers, [](const ImageView* color) {
            return !color || color->Samples() == VK_SAMPLE_COUNT_1_BIT;
        });
    // Without device support, draw to multisampled stand-ins that are resolved into the targets
    const bool resolve_color = mixed_samples && !runtime.device.SupportsMixedSamples();
    renderpass_key.resolve_color = resolve_color;
    renderpass_key.mixed_samples = mixed_samples && !resolve_color;
    renderpass_key.samples = samples;

    renderpass = runtime.render_pass_cache.Get(renderpass_key);
    render_pass_key = renderpass_key;
    runtime_ptr = &runtime;
    render_area.width = std::min(render_area.width, width);
    render_area.height = std::min(render_area.height, height);

    num_color_buffers = static_cast<uint32_t>(num_colors);
    framebuffer_layers = static_cast<uint32_t>(std::max(num_layers, 1));
    // Clamp attachment-less or oversized framebuffers to the Vulkan device limits.
    const VkPhysicalDeviceLimits& limits = runtime.device.DescriptorLimits();
    render_area.width = std::clamp(render_area.width, 1U, limits.maxFramebufferWidth);
    render_area.height = std::clamp(render_area.height, 1U, limits.maxFramebufferHeight);
    framebuffer_layers = std::clamp(framebuffer_layers, 1U, limits.maxFramebufferLayers);
    if (resolve_color) {
        // Same order as RenderPassCache: MSAA color, depth, single-sample resolve color.
        size_t attachment_index{};
        for (size_t slot = 0; slot < NUM_RT; ++slot) {
            if (!color_buffers[slot]) {
                continue;
            }
            const VkFormat format = MaxwellToVK::SurfaceFormat(
                runtime.device, FormatType::Optimal, true, color_buffers[slot]->format).format;
            const TextureCacheRuntime::TirColorScratch& scratch =
                runtime.GetOrCreateTirColorScratch(color_images[slot], format, render_area,
                                                   framebuffer_layers, samples);
            framebuffer_attachments[attachment_index++] = *scratch.view;
            // The copy can not read a slice of a 3D image
            if (True(color_buffers[slot]->flags & VideoCommon::ImageViewFlagBits::Slice)) {
                continue;
            }
            const VideoCommon::SubresourceRange& range = color_buffers[slot]->range;
            const int32_t layers =
                std::min(range.extent.layers, static_cast<int32_t>(framebuffer_layers));
            mixed_samples_color.push_back({
                .target = color_images[slot],
                .scratch = *scratch.image,
                .format = color_buffers[slot]->format,
                .copy{
                    .src_subresource{.base_level = range.base.level,
                                     .base_layer = range.base.layer,
                                     .num_layers = layers},
                    .dst_subresource{.base_level = 0, .base_layer = 0, .num_layers = layers},
                    .src_offset{},
                    .dst_offset{},
                    .extent{render_area.width, render_area.height, 1},
                },
            });
        }
        framebuffer_attachments[attachment_index++] = attachments[num_colors];
        std::copy_n(attachments.begin(), num_colors,
                    framebuffer_attachments.begin() + attachment_index);
    } else {
        std::copy(attachments.begin(), attachments.end(), framebuffer_attachments.begin());
    }
    const uint32_t attachment_count = static_cast<uint32_t>(attachments.size() +
                                                  (resolve_color ? num_colors : 0));
    framebuffer = runtime.device.GetLogical().CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = renderpass,
        .attachmentCount = attachment_count,
        .pAttachments = framebuffer_attachments.data(),
        .width = render_area.width,
        .height = render_area.height,
        .layers = framebuffer_layers,
    });
}

void Framebuffer::LoadMixedSamplesColor() const {
    for (const MixedSamplesColor& color : mixed_samples_color) {
        runtime_ptr->blit_image_helper.BroadcastToMSAA(runtime_ptr->render_pass_cache,
                                                       color.scratch, color.format, color.target,
                                                       samples, color.copy);
    }
}

uint32_t Framebuffer::ColorScratchMask(uint32_t color_write_mask) const {
    if (duplicate_color_attachment_mask == 0) {
        return 0;
    }
    const uint32_t writers = duplicate_color_attachment_mask & color_write_mask;
    if (writers != last_checked_color_write_mask) {
        last_checked_color_write_mask = writers;
        for (size_t slot = 0; slot < NUM_RT; ++slot) {
            if ((writers & (1U << slot)) == 0) {
                continue;
            }
            // Only direct overlaps conflict. In A-B-C, writers A and C may be disjoint.
            const uint32_t new_conflicts = color_attachment_alias_masks[slot] & writers &
                                     ~warned_color_attachment_aliases[slot] & ((1U << slot) - 1);
            for (size_t other = 0; other < slot; ++other) {
                if ((new_conflicts & (1U << other)) == 0) {
                    continue;
                }
                LOG_WARNING(Render_Vulkan,
                            "Color attachments {} and {} overlap with multiple real writers "
                            "(mask {:02x}); Vulkan cannot represent this losslessly, "
                            "preserving guest writers",
                            other, slot, writers);
                warned_color_attachment_aliases[slot] |= 1U << other;
            }
        }
    }
    // No writer: redirect every alias. Preserve all real writers; scratch cannot faithfully
    // emulate simultaneous writes to overlapping storage.
    return duplicate_color_attachment_mask & ~color_write_mask;
}

void Framebuffer::EnsureScratchColorAttachment(size_t slot) const {
    ASSERT(runtime_ptr != nullptr);
    ASSERT(slot < NUM_RT);
    ScratchColorAttachment& scratch = scratch_color_attachments[slot];
    if (scratch.image) {
        return;
    }

    const PixelFormat format = render_pass_key.color_formats[slot];
    ASSERT(format != PixelFormat::Invalid);
    const VkFormat vk_format =
        MaxwellToVK::SurfaceFormat(runtime_ptr->device, FormatType::Optimal, true, format).format;
    const auto create_image = [&](VkSampleCountFlagBits image_samples) {
        return runtime_ptr->memory_allocator.CreateTransientImage(VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = vk_format,
            .extent = {render_area.width, render_area.height, 1},
            .mipLevels = 1,
            .arrayLayers = framebuffer_layers,
            .samples = image_samples,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
                     VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
    };
    const auto create_view = [&](VkImage image) {
        return runtime_ptr->device.GetLogical().CreateImageView(VkImageViewCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = image,
            .viewType = framebuffer_layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                               : VK_IMAGE_VIEW_TYPE_2D,
            .format = vk_format,
            .components{},
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = framebuffer_layers,
            },
        });
    };

    scratch.image = create_image(render_pass_key.resolve_color || render_pass_key.mixed_samples
                                     ? VK_SAMPLE_COUNT_1_BIT
                                     : samples);
    scratch.view = create_view(*scratch.image);
}

VkFramebuffer Framebuffer::HandleVariant(uint32_t color_scratch_mask) const {
    color_scratch_mask &= duplicate_color_attachment_mask;
    if (color_scratch_mask == 0) {
        return *framebuffer;
    }
    for (const auto& [mask, cached] : scratch_framebuffers) {
        if (mask == color_scratch_mask) {
            return *cached;
        }
    }

    std::array<VkImageView, NUM_RT * 2 + 1> attachments = framebuffer_attachments;
    for (size_t slot = 0; slot < NUM_RT; ++slot) {
        if ((color_scratch_mask & (1u << slot)) == 0) {
            continue;
        }
        EnsureScratchColorAttachment(slot);
        const ScratchColorAttachment& scratch = scratch_color_attachments[slot];
        attachments[rt_map[slot] + (render_pass_key.resolve_color ? num_images : 0)] =
            *scratch.view;
    }

    vk::Framebuffer variant = runtime_ptr->device.GetLogical().CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = renderpass,
        .attachmentCount = num_images +
            (render_pass_key.resolve_color ? num_color_buffers : 0),
        .pAttachments = attachments.data(),
        .width = render_area.width,
        .height = render_area.height,
        .layers = framebuffer_layers,
    });
    const VkFramebuffer handle = *variant;
    LOG_DEBUG(Render_Vulkan, "Redirecting duplicate color attachment mask {:02x} to scratch",
              color_scratch_mask);
    scratch_framebuffers.emplace_back(color_scratch_mask, std::move(variant));
    return handle;
}

VkRenderPass Framebuffer::RenderPassVariant(uint32_t color_scratch_mask) const {
    color_scratch_mask &= duplicate_color_attachment_mask;
    if (color_scratch_mask == 0) {
        return renderpass;
    }
    for (const auto& [mask, cached] : scratch_renderpasses) {
        if (mask == color_scratch_mask) {
            return cached;
        }
    }
    RenderPassKey key = render_pass_key;
    key.color_scratch_mask = color_scratch_mask;
    const VkRenderPass variant = runtime_ptr->render_pass_cache.Get(key);
    scratch_renderpasses.emplace_back(color_scratch_mask, variant);
    return variant;
}

VkRenderPass Framebuffer::ClearRenderPass(uint32_t clear_mask) const {
    if (duplicate_color_attachment_mask != 0 || render_pass_key.resolve_color) {
        return VK_NULL_HANDLE;
    }
    for (const std::pair<uint32_t, VkRenderPass>& cached : clear_renderpasses) {
        if (cached.first == clear_mask) {
            return cached.second;
        }
    }
    RenderPassKey key = render_pass_key;
    key.clear_mask = clear_mask;
    const VkRenderPass variant = runtime_ptr->render_pass_cache.Get(key);
    clear_renderpasses.emplace_back(clear_mask, variant);
    return variant;
}

std::array<VkImage, 9> Framebuffer::Images(uint32_t color_scratch_mask) const noexcept {
    std::array<VkImage, 9> result = images;
    color_scratch_mask &= duplicate_color_attachment_mask;
    if (color_scratch_mask == 0) {
        return result;
    }
    for (size_t slot = 0; slot < NUM_RT; ++slot) {
        if ((color_scratch_mask & (1U << slot)) != 0) {
            result[rt_map[slot]] = *scratch_color_attachments[slot].image;
        }
    }
    return result;
}

std::array<VkImageSubresourceRange, 9> Framebuffer::ImageRanges(
    uint32_t color_scratch_mask) const noexcept {
    std::array<VkImageSubresourceRange, 9> result = image_ranges;
    color_scratch_mask &= duplicate_color_attachment_mask;
    if (color_scratch_mask == 0) {
        return result;
    }
    for (size_t slot = 0; slot < NUM_RT; ++slot) {
        if ((color_scratch_mask & (1U << slot)) != 0) {
            result[rt_map[slot]] = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = framebuffer_layers,
            };
        }
    }
    return result;
}

void TextureCacheRuntime::AccelerateImageUpload(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles) {
    if (IsPixelFormatASTC(image.info.format)) {
        if (WillUseGpuBcnTranscode(device, image.info)) {
            return TranscodeAstcToBcn(image, map, swizzles);
        }
        return astc_decoder_pass->Assemble(image, map, swizzles);
    }
    ASSERT(false);
}

bool TextureCacheRuntime::CanAccelerateImageUpload(const Image& image) {
    if (!WillUseGpuBcnTranscode(device, image.info)) {
        return true;
    }
    return AcquireAstcScratch(image) != nullptr;
}

void TextureCacheRuntime::CountAstcScratches() {
    uint64_t bytes = 0;
    for (const AstcScratch& scratch : astc_scratches) {
        bytes += scratch.counted_bytes;
    }
    memory_allocator.SetTemporaryMemory(bytes);
}

void TextureCacheRuntime::ReleaseAstcScratches() {
    const size_t freed = std::erase_if(astc_scratches, [this](const AstcScratch& scratch) {
        return scheduler.IsFree(scratch.tick);
    });
    if (freed != 0) {
        CountAstcScratches();
    }
}

TextureCacheRuntime::AstcScratch* TextureCacheRuntime::AcquireAstcScratch(const Image& image) {
    static constexpr VkFormat DECODE_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
    const ImageInfo& info = image.info;
    const uint32_t levels = static_cast<uint32_t>(info.resources.levels);
    const uint32_t layers = static_cast<uint32_t>(info.resources.layers);
    const std::vector<AstcScratch>::iterator it =
        std::ranges::find_if(astc_scratches, [&](const AstcScratch& scratch) {
            return scratch.width == info.size.width && scratch.height == info.size.height &&
                   scratch.levels == levels && scratch.layers == layers &&
                   scratch.blocks_size == image.converted_size_bytes;
        });
    if (it != astc_scratches.end()) {
        return &*it;
    }
    const uint64_t size = AstcScratchSize(info) + image.converted_size_bytes;
    const auto is_over_limit = [this, size] {
        uint64_t total = size;
        for (const AstcScratch& scratch : astc_scratches) {
            total += scratch.size;
        }
        return total > MAX_ASTC_SCRATCH_SIZE;
    };
    if (is_over_limit()) {
        ReleaseAstcScratches();
        if (!astc_scratches.empty() && is_over_limit()) {
            // The textures recorded so far use the rest. The GPU decodes them all sooner than the
            // CPU would compress the next one. The draw being prepared keeps its staging buffers.
            staging_pool.FinishMidDraw();
            ReleaseAstcScratches();
        }
    }
    AstcScratch created{
        .width = info.size.width,
        .height = info.size.height,
        .levels = levels,
        .layers = layers,
        .blocks_size = image.converted_size_bytes,
        .size = size,
        .image = {},
        .views = {},
        .blocks = {},
        .counted_bytes = 0,
        .is_initialized = false,
        .tick = 0,
        .unused_frames = 0,
    };
    created.image = memory_allocator.TryCreateTemporaryImage(
        VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = DECODE_FORMAT,
            .extent = {info.size.width, info.size.height, 1},
            .mipLevels = levels,
            .arrayLayers = layers,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        },
        created.counted_bytes);
    if (created.image) {
        created.blocks = memory_allocator.TryCreateTemporaryBuffer(
            created.blocks_size,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            created.counted_bytes);
    }
    bool is_created = created.image && created.blocks;
    if (is_created) {
        try {
            for (uint32_t level = 0; level < levels; ++level) {
                created.views.push_back(
                    MakeStorageView(device.GetLogical(), level, *created.image, DECODE_FORMAT));
            }
        } catch (const vk::Exception& exception) {
            if (exception.GetResult() != VK_ERROR_OUT_OF_HOST_MEMORY &&
                exception.GetResult() != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
                throw;
            }
            is_created = false;
        }
    }
    if (!is_created) {
        static uint32_t logged{};
        if (logged++ < 32) {
            LOG_WARNING(Render_Vulkan,
                        "No memory on the GPU to compress a {}x{}x{} ASTC texture: the CPU does it",
                        info.size.width, info.size.height, layers);
        }
        return nullptr;
    }
    AstcScratch& result = astc_scratches.emplace_back(std::move(created));
    CountAstcScratches();
    return &result;
}

void TextureCacheRuntime::TranscodeAstcToBcn(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles) {
    // CanAccelerateImageUpload has made it
    AstcScratch* const scratch = AcquireAstcScratch(image);
    if (scratch == nullptr) {
        ASSERT_MSG(false, "No temporary memory for an ASTC texture");
        return;
    }
    boost::container::small_vector<VkImageView, 16> views;
    for (const VideoCommon::SwizzleParameters& swizzle : swizzles) {
        views.push_back(*scratch->views[swizzle.level]);
    }
    const bool is_reused = std::exchange(scratch->is_initialized, true);
    astc_decoder_pass->AssembleInto(image.info, image.guest_size_bytes,
                                    ASTCDecoderPass::Target{
                                        .image = *scratch->image,
                                        .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
                                        .is_initialized = is_reused,
                                        .views = views,
                                    },
                                    map, swizzles);
    if (is_reused) {
        // The last texture's blocks: its copy has read them before this texture's are written
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            static constexpr VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
        });
    }

    // One buffer holds the blocks of every level
    const bool bc3 = videoSettings.astc_recompression != AstcRecompression::Bc1;
    const uint64_t block_bytes = bc3 ? 16 : 8;
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies;
    uint64_t total = 0;
    for (uint32_t level = 0; level < scratch->levels; ++level) {
        const uint32_t level_width = std::max(scratch->width >> level, 1U);
        const uint32_t level_height = std::max(scratch->height >> level, 1U);
        const uint32_t blocks_x = Common::DivCeil(level_width, 4U);
        const uint32_t blocks_y = Common::DivCeil(level_height, 4U);
        const uint64_t size = uint64_t{blocks_x} * blocks_y * scratch->layers * block_bytes;
        copies.push_back(VideoCommon::BufferImageCopy{
            .buffer_offset = total,
            .buffer_size = size,
            .buffer_row_length = blocks_x * 4,
            .buffer_image_height = blocks_y * 4,
            .image_subresource{
                .base_level = static_cast<int32_t>(level),
                .base_layer = 0,
                .num_layers = static_cast<int32_t>(scratch->layers),
            },
            .image_offset{0, 0, 0},
            .image_extent{level_width, level_height, 1},
        });
        total += size;
    }
    ASSERT(total == scratch->blocks_size);
    for (uint32_t level = 0; level < scratch->levels; ++level) {
        const VideoCommon::BufferImageCopy& copy = copies[level];
        bc_encoder_pass->Encode(*scratch->views[level], copy.image_extent.width,
                                copy.image_extent.height, scratch->layers, bc3, *scratch->blocks,
                                total, copy.buffer_offset);
    }
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        static constexpr VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, barrier);
    });
    image.UploadMemory(*scratch->blocks, 0, copies);
    scratch->tick = scheduler.CurrentTick();
    scratch->unused_frames = 0;
}

void TextureCacheRuntime::TransitionImageLayout(Image& image) {
    if (!image.ExchangeInitialization()) {
        RecordInitialLayout(scheduler, image.Handle(), image.AspectMask());
    }
}

} // namespace Vulkan
