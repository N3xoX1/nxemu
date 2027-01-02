// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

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

/// Image copies recorded one after the other that no barrier has to separate. Each pair of barriers
/// around a copy empties the GPU: games with many sizes of a target make hundreds of them a frame.
struct ImageCopyBatch {
    static constexpr size_t Capacity = 64;
    static constexpr size_t InlineCapacity = 6;
    struct Job {
        VkImage dst_image;
        VkImage src_image;
        size_t first;
        size_t count;
        /// One of the formats has blocks of several texels
        bool has_blocks;
    };
    // All jobs share one region array; the inline size avoids heap spills for the usual copies.
    boost::container::small_vector<Job, InlineCapacity> jobs;
    boost::container::small_vector<VkImageCopy, InlineCapacity> regions;

    bool TryAppend(ImageCopyBatch& next) {
        if (jobs.size() == Capacity) {
            return false;
        }
        // A refused copy has to stay as it was
        Job incoming = next.jobs.front();
        VkImageCopy first_region = next.regions.front();
        if (incoming.count == 1) {
            ReadOriginalSource(incoming, first_region);
        }
        for (const Job& job : jobs) {
            if (job.dst_image == incoming.src_image || job.src_image == incoming.dst_image) {
                return false;
            }
            if (job.dst_image == incoming.dst_image &&
                (job.count != 1 || incoming.count != 1 ||
                 !IndependentSlices(regions[job.first].dstSubresource,
                                    first_region.dstSubresource))) {
                return false;
            }
        }
        incoming.first = regions.size();
        regions.push_back(first_region);
        regions.insert(regions.end(), next.regions.begin() + 1, next.regions.end());
        jobs.push_back(incoming);
        return true;
    }

    void operator()(vk::CommandBuffer cmdbuf, vk::CommandBuffer) const;

private:
    /// A copy of what an earlier job writes can read where that job does instead: the texels are
    /// the same, and both copies can run together
    void ReadOriginalSource(Job& incoming, VkImageCopy& region) const {
        for (const Job& job : jobs) {
            if (job.dst_image != incoming.src_image) {
                continue;
            }
            const VkImageCopy& earlier = regions[job.first];
            if (job.count != 1 || job.has_blocks || incoming.has_blocks ||
                job.src_image == job.dst_image || job.src_image == incoming.dst_image ||
                !Contains(earlier, region)) {
                continue;
            }
            incoming.src_image = job.src_image;
            region.srcOffset.x += earlier.srcOffset.x - earlier.dstOffset.x;
            region.srcOffset.y += earlier.srcOffset.y - earlier.dstOffset.y;
            region.srcSubresource.mipLevel = earlier.srcSubresource.mipLevel;
            region.srcSubresource.baseArrayLayer +=
                earlier.srcSubresource.baseArrayLayer - earlier.dstSubresource.baseArrayLayer;
            return;
        }
    }

    /// True when the later copy only reads what the earlier one writes
    [[nodiscard]] static bool Contains(const VkImageCopy& earlier, const VkImageCopy& later) noexcept {
        const VkImageSubresourceLayers& written = earlier.dstSubresource;
        const VkImageSubresourceLayers& read = later.srcSubresource;
        const auto is_flat = [](const VkImageCopy& copy) {
            return copy.extent.depth == 1 && copy.srcOffset.z == 0 && copy.dstOffset.z == 0 &&
                   copy.srcSubresource.aspectMask == copy.dstSubresource.aspectMask &&
                   copy.srcSubresource.layerCount == copy.dstSubresource.layerCount;
        };
        return is_flat(earlier) && is_flat(later) && written.aspectMask == read.aspectMask &&
               written.mipLevel == read.mipLevel && read.baseArrayLayer >= written.baseArrayLayer &&
               uint64_t{read.baseArrayLayer} + read.layerCount <=
                   uint64_t{written.baseArrayLayer} + written.layerCount &&
               later.srcOffset.x >= earlier.dstOffset.x &&
               later.srcOffset.y >= earlier.dstOffset.y &&
               int64_t{later.srcOffset.x} + later.extent.width <=
                   int64_t{earlier.dstOffset.x} + earlier.extent.width &&
               int64_t{later.srcOffset.y} + later.extent.height <=
                   int64_t{earlier.dstOffset.y} + earlier.extent.height;
    }
};

} // namespace Vulkan
