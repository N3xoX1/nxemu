// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <vulkan/vulkan_core.h>

#include "yuzu_common/alignment.h"

namespace Vulkan {

struct D24S8DownloadPlanes {
    std::array<VkBufferImageCopy, 2> copies;
    VkDeviceSize texels;

    [[nodiscard]] constexpr VkDeviceSize End() const {
        return copies[1].bufferOffset + Common::AlignUp(texels, VkDeviceSize{4});
    }
};

[[nodiscard]] constexpr D24S8DownloadPlanes SplitD24S8Download(VkBufferImageCopy copy,
                                                             VkDeviceSize begin,
                                                             VkDeviceSize alignment) {
    const auto [width, height, depth] = copy.imageExtent;
    const VkDeviceSize texels =
        VkDeviceSize{width} * height * depth * copy.imageSubresource.layerCount;
    copy.bufferOffset = Common::AlignUp(begin, alignment);
    copy.bufferRowLength = 0;
    copy.bufferImageHeight = 0;
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    VkBufferImageCopy stencil = copy;
    stencil.bufferOffset = Common::AlignUp(copy.bufferOffset + texels * 4, alignment);
    stencil.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    return {{copy, stencil}, texels};
}

template <typename Copies>
void AppendD24S8DownloadScatter(const VkBufferImageCopy& dst, VkDeviceSize src_offset,
                                VkDeviceSize dst_offset, Copies& copies) {
    const auto [width, height, depth] = dst.imageExtent;
    const VkDeviceSize row = dst.bufferRowLength ? dst.bufferRowLength : width;
    const VkDeviceSize rows = dst.bufferImageHeight ? dst.bufferImageHeight : height;
    const VkDeviceSize slices = VkDeviceSize{depth} * dst.imageSubresource.layerCount;
    dst_offset += dst.bufferOffset;
    if (row == width && (rows == height || slices == 1)) {
        copies.push_back({src_offset, dst_offset, VkDeviceSize{width} * height * slices * 4});
        return;
    }
    for (VkDeviceSize slice = 0; slice < slices; ++slice) {
        for (VkDeviceSize y = 0; y < height; ++y) {
            const VkDeviceSize dst_row = (slice * rows + y) * row * 4;
            copies.push_back({src_offset, dst_offset + dst_row, VkDeviceSize{width} * 4});
            src_offset += VkDeviceSize{width} * 4;
        }
    }
}

[[nodiscard]] constexpr bool IsD24S8DmaLayout(VkDeviceSize width_bytes, VkDeviceSize pitch_bytes,
                                             VkDeviceSize origin_bytes) {
    return width_bytes > 0 && width_bytes <= pitch_bytes &&
           (width_bytes | pitch_bytes | origin_bytes) % 4 == 0;
}

} // namespace Vulkan
