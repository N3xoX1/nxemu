// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <limits>
#include <optional>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/coherence/resource_identity.h"
#include "yuzu_video_core/texture_cache/dirty_span_tracker.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/image_tiles.h"
#include "yuzu_video_core/texture_cache/image_view_info.h"
#include "yuzu_video_core/texture_cache/readback_schedule.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/view_cache.h"

namespace VideoCommon {

enum class ImageFlagBits : uint32_t {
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
    MergedRows = 1 << 21, ///< The host image has fewer rows than the guest one (HostRowScale): its
                          ///< contents only ever come from guest memory.
    AwaitsReadback = 1 << 22,
};
DECLARE_ENUM_FLAG_OPERATORS(ImageFlagBits)

/// Bounds all writes since allocation. A missing bound is sticky because a
/// later narrow draw cannot prove that pixels further right are dead.
struct AttachmentWriteBounds {
    constexpr void Record(uint32_t width) noexcept {
        if (width == 0) {
            widest = std::numeric_limits<uint32_t>::max();
        } else if (width > widest) {
            widest = width;
        }
    }

    [[nodiscard]] constexpr bool Fits(uint32_t width) const noexcept {
        return widest != 0 && widest != std::numeric_limits<uint32_t>::max() && widest <= width;
    }

private:
    uint32_t widest{};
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
               layers.base_level >= int64_t{write.base.level} + write.extent.levels ||
               layers.base_layer >= int64_t{write.base.layer} + write.extent.layers ||
               int64_t{layers.base_layer} + layers.num_layers <= write.base.layer;
    }
};

struct NullImageParams {};

struct ImageBase {
    explicit ImageBase(const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr);
    explicit ImageBase(const NullImageParams&);

    [[nodiscard]] std::optional<SubresourceBase> TryFindBase(GPUVAddr other_addr) const noexcept;

    [[nodiscard]] ImageViewId FindView(const ImageViewInfo& view_info) const noexcept;

    void InsertView(const ImageViewInfo& view_info, ImageViewId image_view_id);

    [[nodiscard]] bool IsSafeDownload() const noexcept;

    [[nodiscard]] bool Overlaps(DAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const DAddr overlap_end = overlap_cpu_addr + overlap_size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const GPUVAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + guest_size_bytes;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    void CheckBadOverlapState();
    void CheckAliasState();

    bool HasScaled() const {
        return has_scaled;
    }

    ImageInfo info;

    uint32_t guest_size_bytes = 0;
    uint32_t unswizzled_size_bytes = 0;
    uint32_t converted_size_bytes = 0;
    uint32_t scale_rating = 0;
    uint64_t scale_tick = 0;
    bool has_scaled = false;
    // A linked image has been added or had its contents updated since the last alias scan.
    bool aliases_dirty = false;
    // The only alias still holds the bytes copied from this image.
    bool alias_published = false;

    size_t channel = 0;
    // Page-table storage owning this image; garbage collection can run on another channel.
    size_t gpu_page_table_index = SIZE_MAX;

    // The parts of a sparse image that had memory at the last upload: the others are cleared, as
    // pages without memory read as zero. Empty when what the others hold is not known.
    std::optional<std::vector<DirtyByteSpan>> uploaded_spans;
    // `modification_tick` when the parts without memory were last all cleared: the GPU can have
    // written to them since.
    uint64_t cleared_tick = 0;

    // Set by a host that gave the image no memory of its own, only to the tiles in use. Reads of
    // the other tiles return zero, and writes to them do nothing.
    std::optional<ImageTiles> tiles;

    ImageFlagBits flags = ImageFlagBits::CpuModified;

    GPUVAddr gpu_addr = 0;
    DAddr cpu_addr = 0;
    DAddr cpu_addr_end = 0;

    uint64_t modification_tick = 0;
    /// Host command buffer tick of the last GPU write
    uint64_t host_write_tick = 0;
    /// Host command buffer tick of the last command filling the image, uploads and copies included
    uint64_t host_content_tick = 0;
    /// Host command buffer tick of the last attachment clear
    uint64_t host_clear_tick = 0;
    /// Modification tick of the contents last written back to guest memory
    uint64_t published_tick = 0;
    /// The last write back only covered the pages the CPU observed
    bool published_observed_pages = false;
    /// Modification tick of the last GPU write; alias synchronization does not change it
    uint64_t gpu_write_tick = 0;
    AttachmentWriteBounds write_bounds;
    /// Attachment barrier tick, plus one, of the last write to the image as a render target
    uint64_t attachment_write_tick = 0;
    /// Last frame in which the image was bound as a render target
    uint64_t last_render_frame = std::numeric_limits<uint64_t>::max();
    /// Last frame in which the image was prepared for a real non-target use (sampling/copy/blit)
    uint64_t last_eager_use_frame = std::numeric_limits<uint64_t>::max();
    /// Last frame in which a guest texture table held the image: a shader may not read it
    uint64_t last_table_use_frame = std::numeric_limits<uint64_t>::max();
    /// Bit N is set when the image was bound as a render target N frames before last_render_frame
    uint32_t render_frame_bits = 0;
    size_t lru_index = SIZE_MAX;

    std::array<uint32_t, MAX_MIP_LEVELS> mip_level_offsets{};

    ViewCache<ImageViewInfo> image_view_infos;
    std::vector<ImageViewId> image_view_ids;

    boost::container::small_vector<uint32_t, 16> slice_offsets;
    boost::container::small_vector<SubresourceBase, 16> slice_subresources;

    std::vector<AliasedImage> aliased_images;
    std::vector<ImageId> overlapping_images;
    /// Overlapping images with several samples, kept to avoid walking the list on each draw
    uint32_t msaa_overlap_count = 0;
    ImageMapId map_view_id{};
    /// What the next upload has to read from guest memory (cold)
    DirtySpanTracker dirty_spans;
    /// Coherence::GuestReadbacks serial when dirty_spans was last cleared (cold)
    uint64_t guest_readback_serial = 0;
    ReadbackSchedule readback_schedule;
    /// Globally unique, never-recycled image identity for coherence tracking (cold)
    Coherence::ResourceIdentity resource_uid;
};

struct ImageMapView {
    explicit ImageMapView(GPUVAddr gpu_addr, DAddr cpu_addr, size_t size, ImageId image_id);

    [[nodiscard]] bool Overlaps(DAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const DAddr overlap_end = overlap_cpu_addr + overlap_size;
        const DAddr cpu_addr_end = cpu_addr + size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const GPUVAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + size;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    GPUVAddr gpu_addr;
    DAddr cpu_addr;
    size_t size;
    ImageId image_id;
    bool picked{};
};

struct ImageAllocBase {
    std::vector<ImageId> images;
};

bool AddImageAlias(ImageBase& lhs, ImageBase& rhs, ImageId lhs_id, ImageId rhs_id);

} // namespace VideoCommon
