// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/texture_cache/reinterpret_copies.h"

#include <algorithm>
#include <numeric>

#include "video_settings.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/util.h"

namespace VideoCommon {
namespace {
bool ValidSubresource(const SubresourceLayers& sub, const ImageInfo& info) {
    return sub.base_level >= 0 && sub.base_level < info.resources.levels && sub.base_level < 32 &&
           sub.base_layer >= 0 && sub.base_layer < info.resources.layers && sub.num_layers > 0;
}

bool IsInside(const Offset3D& offset, const Extent3D& size) {
    return offset.x >= 0 && offset.y >= 0 && offset.z >= 0 &&
           static_cast<uint32_t>(offset.x) < size.width && static_cast<uint32_t>(offset.y) < size.height &&
           static_cast<uint32_t>(offset.z) < size.depth;
}

Extent3D HostSize(const ImageBase& image, const Settings::ResolutionScalingInfo& resolution) {
    Extent3D size = image.info.size;
    if (True(image.flags & ImageFlagBits::Rescaled)) {
        size.width = resolution.ScaleUp(size.width);
        if (image.info.type == ImageType::e2D) {
            size.height = resolution.ScaleUp(size.height);
        }
    }
    return size;
}
} // Anonymous namespace

ReinterpretCopies MakeReinterpretCopies(const ImageBase& dst, const ImageBase& src,
                                        std::span<const ImageCopy> copies,
                                        const Settings::ResolutionScalingInfo& resolution) {
    return MakeReinterpretCopies(dst.info, HostSize(dst, resolution), src.info,
                                 HostSize(src, resolution), copies);
}

ReinterpretCopies MakeReinterpretCopies(const ImageInfo& dst, Extent3D dst_size,
                                        const ImageInfo& src, Extent3D src_size,
                                        std::span<const ImageCopy> copies) {
    using VideoCore::Surface::BytesPerBlock;
    using VideoCore::Surface::DefaultBlockWidth;

    ReinterpretCopies result;
    const uint32_t src_unit = BytesPerBlock(src.format) / DefaultBlockWidth(src.format);
    const uint32_t dst_unit = BytesPerBlock(dst.format) / DefaultBlockWidth(dst.format);
    if (src_unit == 0 || dst_unit == 0) {
        return result;
    }
    const uint32_t dst_granularity = src_unit / std::gcd(src_unit, dst_unit);
    result.reserve(copies.size());
    for (ImageCopy copy : copies) {
        if (!ValidSubresource(copy.src_subresource, src) ||
            !ValidSubresource(copy.dst_subresource, dst)) {
            continue;
        }
        const Extent3D src_mip = MipSize(src_size, copy.src_subresource.base_level);
        const Extent3D dst_mip = MipSize(dst_size, copy.dst_subresource.base_level);
        if (!IsInside(copy.src_offset, src_mip) || !IsInside(copy.dst_offset, dst_mip)) {
            continue;
        }
        const uint64_t src_byte_offset = static_cast<uint64_t>(copy.src_offset.x) * src_unit;
        if (src_byte_offset % dst_unit != 0) {
            continue;
        }
        const uint64_t available_src_bytes =
            static_cast<uint64_t>(src_mip.width - copy.src_offset.x) * src_unit;
        copy.extent.width = std::min({
            copy.extent.width,
            static_cast<uint32_t>(available_src_bytes / dst_unit),
            dst_mip.width - static_cast<uint32_t>(copy.dst_offset.x),
        });
        // Each copied source row must occupy exactly the bytes written to the destination row.
        // Otherwise the last texel can read uninitialized scratch.
        copy.extent.width -= copy.extent.width % dst_granularity;
        copy.extent.height = std::min({
            copy.extent.height,
            src_mip.height - static_cast<uint32_t>(copy.src_offset.y),
            dst_mip.height - static_cast<uint32_t>(copy.dst_offset.y),
        });
        copy.extent.depth = std::min({
            copy.extent.depth,
            src_mip.depth - static_cast<uint32_t>(copy.src_offset.z),
            dst_mip.depth - static_cast<uint32_t>(copy.dst_offset.z),
        });
        const int32_t layers = std::min({
            copy.src_subresource.num_layers,
            copy.dst_subresource.num_layers,
            src.resources.layers - copy.src_subresource.base_layer,
            dst.resources.layers - copy.dst_subresource.base_layer,
        });
        copy.src_subresource.num_layers = layers;
        copy.dst_subresource.num_layers = layers;
        copy.src_offset.x = static_cast<int32_t>(src_byte_offset / dst_unit);
        if (copy.extent.width != 0 && copy.extent.height != 0 && copy.extent.depth != 0) {
            result.push_back(copy);
        }
    }
    return result;
}

} // namespace VideoCommon
