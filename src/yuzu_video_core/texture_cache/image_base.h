// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <limits>
#include <optional>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_video_core/coherence/resource_identity.h"
#include "yuzu_video_core/texture_cache/dirty_span_tracker.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/image_view_info.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {

enum class ImageFlagBits : u32 {
    AcceleratedUpload = 1 << 0, ///< Upload can be accelerated in the GPU
    Converted = 1 << 1,   ///< Guest format is not supported natively and it has to be converted
    CpuModified = 1 << 2, ///< Contents have been modified from the CPU
    GpuModified = 1 << 3, ///< Contents have been modified from the GPU
    Tracked = 1 << 4,     ///< Writes and reads are being hooked from the CPU JIT
    Strong = 1 << 5,      ///< Exists in the image table, the dimensions are can be trusted
    Registered = 1 << 6,  ///< True when the image is registered
    Picked = 1 << 7,      ///< Temporary flag to mark the image as picked
    Remapped = 1 << 8,    ///< Image has been remapped.
    Sparse = 1 << 9,      ///< Image has non continuous submemory.

    // Garbage Collection Flags
    BadOverlap = 1 << 10, ///< This image overlaps other but doesn't fit, has higher
                          ///< garbage collection priority
    Alias = 1 << 11,      ///< This image has aliases and has priority on garbage
                          ///< collection
    CostlyLoad = 1 << 12, ///< Protected from low-tier GC as it is costly to load back.

    // Rescaler
    Rescaled = 1 << 13,
    CheckingRescalable = 1 << 14,
    IsRescalable = 1 << 15,

    AsynchronousDecode = 1 << 16,
    IsDecoding = 1 << 17, ///< Is currently being decoded asynchronously.
    DownloadQueued = 1 << 18, ///< Image has a swizzle download queued in uncommitted_downloads.
    NativeReadTracked = 1 << 19, ///< Native reads require GPU-written image data downloaded.
    EagerAliasSync = 1 << 20, ///< Synced from an alias while sampled; synced when that alias
                              ///< stops being a render target instead.
};
DECLARE_ENUM_FLAG_OPERATORS(ImageFlagBits)

/// Bounds all writes since allocation. A missing bound is sticky because a
/// later narrow draw cannot prove that pixels further right are dead.
struct AttachmentWriteBounds {
    constexpr void Record(u32 width) noexcept {
        if (width == 0) {
            widest = std::numeric_limits<u32>::max();
        } else if (width > widest) {
            widest = width;
        }
    }

    [[nodiscard]] constexpr bool Fits(u32 width) const noexcept {
        return widest != 0 && widest != std::numeric_limits<u32>::max() && widest <= width;
    }

private:
    u32 widest{};
};

struct ImageViewInfo;

struct AliasedImage {
    std::vector<ImageCopy> copies;
    ImageId id;

    [[nodiscard]] static constexpr bool Disjoint(const SubresourceLayers& layers,
                                                  const SubresourceRange& write) noexcept {
        if (layers.base_level < 0 || layers.base_layer < 0 || layers.num_layers <= 0 ||
            write.base.level < 0 || write.base.layer < 0 ||
            write.extent.levels <= 0 || write.extent.layers <= 0) {
            return false;
        }
        return layers.base_level < write.base.level ||
               layers.base_level >= s64{write.base.level} + write.extent.levels ||
               layers.base_layer >= s64{write.base.layer} + write.extent.layers ||
               s64{layers.base_layer} + layers.num_layers <= write.base.layer;
    }
};

struct NullImageParams {};

struct ImageBase {
    explicit ImageBase(const ImageInfo& info, GPUVAddr gpu_addr, VAddr cpu_addr);
    explicit ImageBase(const NullImageParams&);

    [[nodiscard]] std::optional<SubresourceBase> TryFindBase(GPUVAddr other_addr) const noexcept;

    [[nodiscard]] ImageViewId FindView(const ImageViewInfo& view_info) const noexcept;

    void InsertView(const ImageViewInfo& view_info, ImageViewId image_view_id);

    [[nodiscard]] bool IsSafeDownload() const noexcept;

    [[nodiscard]] bool Overlaps(VAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_cpu_addr + overlap_size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + guest_size_bytes;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    void CheckBadOverlapState();
    void CheckAliasState();

    bool HasScaled() const {
        return has_scaled;
    }

    ImageInfo info;

    u32 guest_size_bytes = 0;
    u32 unswizzled_size_bytes = 0;
    u32 converted_size_bytes = 0;
    u32 scale_rating = 0;
    u64 scale_tick = 0;
    bool has_scaled = false;
    // A linked image has been added or had its contents updated since the last alias scan.
    bool aliases_dirty = false;
    // The only alias still holds the bytes copied from this image.
    bool alias_published = false;

    size_t channel = 0;
    // Page-table storage owning this image; garbage collection can run on another channel.
    size_t gpu_page_table_index = SIZE_MAX;

    ImageFlagBits flags = ImageFlagBits::CpuModified;

    GPUVAddr gpu_addr = 0;
    VAddr cpu_addr = 0;
    VAddr cpu_addr_end = 0;

    u64 modification_tick = 0;
    /// Host command buffer tick of the last GPU write
    u64 host_write_tick = 0;
    /// Host command buffer tick of the last attachment clear
    u64 host_clear_tick = 0;
    /// Modification tick of the contents last written back to guest memory
    u64 published_tick = 0;
    /// The last write back only covered the pages the CPU observed
    bool published_observed_pages = false;
    /// Modification tick of the last GPU write; alias synchronization does not change it
    u64 gpu_write_tick = 0;
    AttachmentWriteBounds write_bounds;
    /// Attachment barrier tick, plus one, of the last write to the image as a render target
    u64 attachment_write_tick = 0;
    /// Last frame in which the image was bound as a render target
    u64 last_render_frame = std::numeric_limits<u64>::max();
    /// Last frame in which the image was prepared for a real non-target use (sampling/copy/blit)
    u64 last_eager_use_frame = std::numeric_limits<u64>::max();
    /// Bit N is set when the image was bound as a render target N frames before last_render_frame
    u32 render_frame_bits = 0;
    size_t lru_index = SIZE_MAX;

    std::array<u32, MAX_MIP_LEVELS> mip_level_offsets{};

    std::vector<ImageViewInfo> image_view_infos;
    std::vector<ImageViewId> image_view_ids;

    boost::container::small_vector<u32, 16> slice_offsets;
    boost::container::small_vector<SubresourceBase, 16> slice_subresources;

    std::vector<AliasedImage> aliased_images;
    std::vector<ImageId> overlapping_images;
    /// Overlapping images with several samples, kept to avoid walking the list on each draw
    u32 msaa_overlap_count = 0;
    ImageMapId map_view_id{};
    /// What the next upload has to read from guest memory (cold)
    DirtySpanTracker dirty_spans;
    /// Coherence::GuestReadbacks serial when dirty_spans was last cleared (cold)
    u64 guest_readback_serial = 0;
    /// Globally unique, never-recycled image identity for coherence tracking (cold)
    Coherence::ResourceIdentity resource_uid;
};

struct ImageMapView {
    explicit ImageMapView(GPUVAddr gpu_addr, VAddr cpu_addr, size_t size, ImageId image_id);

    [[nodiscard]] bool Overlaps(VAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_cpu_addr + overlap_size;
        const VAddr cpu_addr_end = cpu_addr + size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const GPUVAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + size;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    GPUVAddr gpu_addr;
    VAddr cpu_addr;
    size_t size;
    ImageId image_id;
    bool picked{};
};

struct ImageAllocBase {
    std::vector<ImageId> images;
};

bool AddImageAlias(ImageBase& lhs, ImageBase& rhs, ImageId lhs_id, ImageId rhs_id);

} // namespace VideoCommon
