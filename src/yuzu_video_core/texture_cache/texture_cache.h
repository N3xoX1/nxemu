// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <boost/container/small_vector.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>

#include "module_common/assert_format.h"
#include "video_settings.h"
#include "common/alignment.h"
#include "common/range_sets.inc"
#include "common/scope_exit.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/frame_log.h"
#include "yuzu_video_core/gpu_write_history.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/rare_readbacks.h"
#include "yuzu_video_core/texture_cache/cpu_read_textures.h"
#include "yuzu_video_core/texture_cache/format_lookup_table.h"
#include "yuzu_video_core/texture_cache/full_clear.h"
#include "yuzu_video_core/texture_cache/image_copy_coverage.h"
#include "yuzu_video_core/texture_cache/image_view_base.h"
#include "yuzu_video_core/texture_cache/image_view_invalidation.h"
#include "yuzu_video_core/texture_cache/observed_readback_plan.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/texture_cache/texture_cache_base.h"
#include "yuzu_video_core/texture_cache/tracked_page_changes.h"
#include "yuzu_video_core/texture_cache/util.h"
#include "yuzu_video_core/textures/swizzle_range.h"
#include "yuzu_video_core/ir/draw_blocks.h"

namespace VideoCommon
{

using Tegra::Texture::TICEntry;
using Tegra::Texture::TSCEntry;
using VideoCore::Surface::GetFormatType;
using VideoCore::Surface::PixelFormat;
using VideoCore::Surface::SurfaceType;
using namespace Common::Literals;

// Keep the capacity during sustained large uploads, but release a one-off
// allocation after five seconds of small/no requests at 60 FPS. Resetting
// the logical size does not free memory, and makes the next frame's request
// size observable without adding work to the upload path.
inline void MaintainScratch(Common::ScratchBuffer<uint8_t> & scratch, size_t keep_bytes, uint32_t & small_frames,
                            size_t & peak_bytes)
{
    static constexpr uint32_t SCRATCH_IDLE_FRAMES = 300;
    peak_bytes = std::max(peak_bytes, scratch.capacity());
    if (scratch.capacity() <= keep_bytes || scratch.size() > keep_bytes)
    {
        small_frames = 0;
    }
    else if (++small_frames >= SCRATCH_IDLE_FRAMES)
    {
        scratch = Common::ScratchBuffer<uint8_t>{keep_bytes};
        small_frames = 0;
    }
    scratch.resize_destructive(0);
}

inline void ScaleLowerMipWithChain(ImageBase & chain, ImageBase & mip)
{
    const bool is_lower_mip = chain.aliased_images.back().copies.front().dst_subresource.base_level > 0;
    if (chain.info.rescaleable && is_lower_mip)
    {
        mip.info.rescaleable = true;
        mip.info.downscaleable = chain.info.downscaleable;
    }
}

template <class P>
TextureCache<P>::TextureCache(Runtime & runtime_, Tegra::MaxwellDeviceMemoryManager & device_memory_) : runtime{runtime_}, device_memory{device_memory_}
{
    // Configure null sampler
    TSCEntry sampler_descriptor{};
    sampler_descriptor.min_filter.Assign(Tegra::Texture::TextureFilter::Linear);
    sampler_descriptor.mag_filter.Assign(Tegra::Texture::TextureFilter::Linear);
    sampler_descriptor.mipmap_filter.Assign(Tegra::Texture::TextureMipmapFilter::Linear);
    sampler_descriptor.cubemap_anisotropy.Assign(1);

    // These values were chosen based on typical peak swizzle data sizes seen in some titles
    static constexpr size_t SWIZZLE_DATA_BUFFER_INITIAL_CAPACITY = 8_MiB;
    static constexpr size_t UNSWIZZLE_DATA_BUFFER_INITIAL_CAPACITY = 1_MiB;
    swizzle_data_buffer.resize_destructive(SWIZZLE_DATA_BUFFER_INITIAL_CAPACITY);
    unswizzle_data_buffer.resize_destructive(UNSWIZZLE_DATA_BUFFER_INITIAL_CAPACITY);

    // Make sure the first index is reserved for the null resources
    // This way the null resource becomes a compile time constant
    void(slot_images.insert(NullImageParams{}));
    void(slot_image_views.insert(runtime, NullImageViewParams{}));
    void(slot_samplers.insert(runtime, SamplerInfo(sampler_descriptor)));
    MarkHostContents(slot_images[NULL_IMAGE_ID]);

    if constexpr (HAS_DEVICE_MEMORY_INFO)
    {
        memory_levels = MemoryBudget::From(runtime.GetDeviceLocalMemory(), MEMORY_FLOOR);
    }
    else
    {
        memory_levels.minimum = 0;
        memory_levels.expected = MEMORY_FLOOR.expected + 512_MiB;
        memory_levels.critical = MEMORY_FLOOR.critical + 1_GiB;
        memory_levels.emergency = memory_levels.critical;
    }
}

template <class P>
TextureCache<P>::~TextureCache()
{
    DrainGCReadbacks();
}

template <class P>
void TextureCache<P>::DrainGCReadbacks()
{
    if constexpr (SUPPORTS_ASYNC_GC)
    {
        for (GCReadback & readback : gc_readbacks)
        {
            if (readback.id)
            {
                // RunGarbageCollector has already submitted these copies. Waiting for
                // their ticks avoids submitting a fresh batch during destruction.
                runtime.Wait(readback.tick);
                runtime.FreeDeferredStagingBuffer(readback.map);
            }
        }
        gc_readbacks.clear();
        gc_readback_ids.clear();
        gc_readback_bytes = 0;
    }
}

template <class P>
bool TextureCache<P>::QueueGCReadback(ImageId id)
{
    if constexpr (!SUPPORTS_ASYNC_GC)
    {
        return false;
    }
    else
    {
        Image & image = slot_images[id];
        if (image.unswizzled_size_bytes == 0 || image.unswizzled_size_bytes > GC_READBACK_LIMIT)
        {
            return false;
        }
        // The image may belong to a channel other than the bound one; the poll writes it
        // back through its own address space.
        const std::optional<size_t> address_space = ImageAddressSpace(image);
        if (!address_space)
        {
            return false;
        }
        if (gc_readback_ids.contains(id))
        {
            return true;
        }
        // The staging pool can hand out a larger buffer, which leaves the queue above the limit
        const size_t capacity = std::bit_ceil(size_t(image.unswizzled_size_bytes));
        if (gc_readback_bytes + capacity > GC_READBACK_LIMIT)
        {
            return false;
        }
        AsyncBuffer map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes, true);
        image.DownloadMemory(map, FullDownloadCopies(image.info));
        gc_readbacks.push_back({id, image.modification_tick, lru_cache.GetTick(image.lru_index),
                                runtime.CurrentTick(), *address_space,
                                image.gpu_page_table_index, map});
        gc_readback_ids.insert(id);
        gc_readback_bytes += map.mapped_span.size_bytes();
        return true;
    }
}

// Sorts the ranges
inline bool RangesCover(std::span<std::pair<DAddr, DAddr>> ranges, DAddr begin, DAddr end)
{
    std::ranges::sort(ranges);
    for (const std::pair<DAddr, DAddr> & range : ranges)
    {
        if (range.first > begin)
        {
            break;
        }
        begin = std::max(begin, range.second);
    }
    return !ranges.empty() && begin >= end;
}

template <class P>
bool TextureCache<P>::IsCoveredByNewerWrites(ImageId id, const ImageBase & image)
{
    if (True(image.flags & ImageFlagBits::Sparse))
    {
        return false;
    }
    boost::container::small_vector<std::pair<DAddr, DAddr>, 8> ranges;
    ForEachImageInRegion(image.cpu_addr, image.guest_size_bytes, [&](ImageId other_id, ImageBase & other) {
        // The CPU can have replaced the newer image since. A write to an image with several levels
        // or layers does not tell which one it covers.
        const bool writes_whole_image =
            other.info.resources.levels == 1 && other.info.resources.layers == 1;
        if (other_id != id && writes_whole_image && True(other.flags & ImageFlagBits::GpuModified) &&
            False(other.flags & (ImageFlagBits::Sparse | ImageFlagBits::CpuModified)) &&
            other.gpu_write_tick > image.gpu_write_tick)
        {
            ranges.emplace_back(other.cpu_addr, other.cpu_addr_end);
        }
    });
    return RangesCover(ranges, image.cpu_addr, image.cpu_addr_end);
}

template <class P>
uint64_t TextureCache<P>::ImageBaseBytes(const ImageBase & image) noexcept
{
    if (image.tiles)
    {
        return image.tiles->BoundBytes();
    }
    uint64_t tentative_size = std::max(image.guest_size_bytes, image.unswizzled_size_bytes);
    if ((IsPixelFormatASTC(image.info.format) &&
         True(image.flags & ImageFlagBits::AcceleratedUpload)) ||
        True(image.flags & ImageFlagBits::Converted))
    {
        tentative_size = TranscodedAstcSize(tentative_size, image.info.format);
    }
    return Common::AlignUp(tentative_size, 1024);
}

template <class P>
uint64_t TextureCache<P>::ImageTrackedBytes(const ImageBase & image) noexcept
{
    return ImageBaseBytes(image) + (image.HasScaled() ? GetScaledImageSizeBytes(image) : 0);
}

template <class P>
uint64_t TextureCache<P>::PollGCReadbacks(bool now)
{
    uint64_t evicted_bytes = 0;
    if constexpr (SUPPORTS_ASYNC_GC)
    {
        // Many readbacks can end in the same frame, and writing them all back would hold it
        const bool may_wait = !now && total_used_memory < memory_levels.critical;
        size_t written_bytes = 0;
        while (!gc_readbacks.empty())
        {
            GCReadback & readback = gc_readbacks.front();
            if (!readback.id)
            {
                gc_readbacks.pop_front();
                continue;
            }
            if (!runtime.IsFree(readback.tick))
            {
                break;
            }
            const ImageId id = readback.id;
            Image & image = slot_images[id];
            const AddressSpaceMap::iterator owner = address_spaces.find(readback.address_space);
            // Do not permanently reject an unchanged image because an alias is
            // newer: every GC pass would cancel and requeue it without retiring it.
            const bool unchanged =
                image.IsSafeDownload() &&
                image.modification_tick == readback.modification_tick &&
                lru_cache.GetTick(image.lru_index) == readback.last_use_tick &&
                owner != address_spaces.end() &&
                owner->second.storage_id * 2 == readback.storage_index;
            if (unchanged && may_wait && written_bytes != 0 &&
                written_bytes + image.unswizzled_size_bytes > GC_WRITE_BACK_PER_FRAME)
            {
                break;
            }
            gc_readback_ids.erase(id);
            if (unchanged)
            {
                const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
                NewerOverlapGuard guard{*this, id, image, image.gpu_write_tick};
                if (!guard.Covered())
                {
                    WriteBackImage(*owner->second.gpu_memory, image, copies, readback.map.mapped_span);
                    written_bytes += image.unswizzled_size_bytes;
                }
                evicted_bytes += ImageTrackedBytes(image);
                if (IsMemoryProfileEnabled())
                {
                    eviction_reuploads.RecordEviction(image.cpu_addr, image.guest_size_bytes);
                }
                if (True(image.flags & ImageFlagBits::Tracked))
                {
                    UntrackImage(image, id);
                }
                UnregisterImage(id);
                DeleteImage(id, false, &gc_removed_views, true);
            }
            gc_readback_bytes -= readback.map.mapped_span.size_bytes();
            runtime.FreeDeferredStagingBuffer(readback.map);
            gc_readbacks.pop_front();
        }
    }
    return evicted_bytes;
}

template <class P>
std::optional<size_t> TextureCache<P>::ImageAddressSpace(const ImageBase & image) const
{
    if (image.gpu_page_table_index == channel_state->gpu_page_table_index)
    {
        return current_address_space;
    }
    for (const auto & [id, address_space] : address_spaces)
    {
        if (address_space.storage_id * 2 == image.gpu_page_table_index)
        {
            return id;
        }
    }
    return std::nullopt;
}

template <class P>
Tegra::MemoryManager * TextureCache<P>::ImageGpuMemory(const ImageBase & image) const
{
    if (image.gpu_page_table_index == channel_state->gpu_page_table_index)
    {
        return gpu_memory;
    }
    const std::optional<size_t> id = ImageAddressSpace(image);
    return id ? address_spaces.at(*id).gpu_memory : nullptr;
}

template <class P>
void TextureCache<P>::CancelPendingDownloads(ImageId id)
{
    slot_images[id].flags &= ~(ImageFlagBits::DownloadQueued | ImageFlagBits::AwaitsReadback);
    std::erase(images_awaiting_readback, id);
    // The slot is erased (and may be reused) before queued downloads are processed.
    // Uncommitted copies were not recorded yet, so drop them; committed copies already
    // target the sentenced image and only need their publication skipped.
    std::erase_if(uncommitted_downloads, [id](const PendingDownload & download) {
        return download.object_id == id;
    });
    for (std::vector<PendingDownload> & downloads : committed_downloads)
    {
        for (PendingDownload & download : downloads)
        {
            if (download.object_id == id)
            {
                download.discarded = true;
            }
        }
    }
}

template <class P>
void TextureCache<P>::CancelPendingDownloads(std::span<const ImageId> ids)
{
    if (ids.empty())
    {
        return;
    }
    const auto listed = [ids](Common::SlotId id) {
        return std::ranges::find(ids, ImageId{id}) != ids.end();
    };
    if (!uncommitted_downloads.empty() || !images_awaiting_readback.empty())
    {
        for (const ImageId id : ids)
        {
            slot_images[id].flags &= ~(ImageFlagBits::DownloadQueued | ImageFlagBits::AwaitsReadback);
        }
        std::erase_if(images_awaiting_readback, listed);
        std::erase_if(uncommitted_downloads, [&listed](const PendingDownload & download) {
            return listed(download.object_id);
        });
    }
    for (std::vector<PendingDownload> & downloads : committed_downloads)
    {
        for (PendingDownload & download : downloads)
        {
            if (!download.discarded && listed(download.object_id))
            {
                download.discarded = true;
            }
        }
    }
}

template <class P>
void TextureCache<P>::CancelGCReadback(ImageId id)
{
    if constexpr (SUPPORTS_ASYNC_GC)
    {
        if (gc_readback_ids.erase(id) == 0)
        {
            return;
        }
        for (GCReadback & readback : gc_readbacks)
        {
            if (readback.id != id)
            {
                continue;
            }
            // The slot may be reused after DeleteImage. Complete its old copy
            // before freeing either its source image or its staging allocation.
            runtime.Wait(readback.tick);
            gc_readback_bytes -= readback.map.mapped_span.size_bytes();
            runtime.FreeDeferredStagingBuffer(readback.map);
            readback.id = {};
            break;
        }
    }
}

template <class P>
uint64_t TextureCache<P>::FinishGCReadbacks(bool now)
{
    const FrameLog::Part frame_part{FrameTime::Memory};
    gc_removed_views.clear();
    const uint64_t evicted_bytes = PollGCReadbacks(now);
    if (evicted_bytes != 0)
    {
        InvalidateCollectedImages();
    }
    return evicted_bytes;
}

template <class P>
void TextureCache<P>::InvalidateCollectedImages()
{
    // GC never reads the descriptor tables. Invalidate each channel's tables once,
    // even if multiple images were deleted, before rendering can resume.
    if (gc_descriptor_tables_dirty)
    {
        InvalidateImageTables();
        gc_descriptor_tables_dirty = false;
    }
    // GC never creates image views. Their retired IDs can be invalidated as one
    // batch before any draw or view allocation can reuse them.
    RemoveImageViewReferences(gc_removed_views);
    RemoveFramebuffers(gc_removed_views);
}

template <class P>
uint64_t TextureCache<P>::RunGarbageCollector(bool now)
{
    const bool trims = memory_trim.IsActive();
    const FrameLog::Part frame_part{FrameTime::Memory};
    gc_removed_views.clear();
    uint64_t evicted_bytes = PollGCReadbacks(now);
    const size_t queued_before = gc_readbacks.size();
    bool high_priority_mode = false;
    bool aggressive_mode = false;
    uint64_t ticks_to_destroy = 0;
    size_t num_iterations = 0;
    size_t max_visits = 0;
    size_t cheap_overlap_budget = 0;

    const auto Configure = [&](bool allow_aggressive) {
        high_priority_mode = trims || total_used_memory >= memory_levels.expected;
        aggressive_mode = trims || (allow_aggressive && total_used_memory >= memory_levels.critical);
        // Keep normal-pressure eviction lazy enough (300 frames, ~3-5s) that
        // dynamic-resolution titles (e.g. Fast RMX) do not thrash their active
        // resolution set every 0.5s with delete/re-create/unswizzle/residency churn.
        ticks_to_destroy = aggressive_mode ? 10 : high_priority_mode ? 25 : 300;
        num_iterations = aggressive_mode ? 40 : (high_priority_mode ? 20 : 10);
        // Separate visit cap from actual deletions so non-evictable CostlyLoad /
        // live render targets at the head of the LRU do not starve eviction of dead
        // dynamic-resolution BadOverlap render targets sitting behind them.
        max_visits = aggressive_mode ? 320 : (high_priority_mode ? 160 : 128);
        cheap_overlap_budget = aggressive_mode ? 128 : 64;
        if (now)
        {
            num_iterations = max_visits = cheap_overlap_budget = std::numeric_limits<size_t>::max();
        }
    };
    const bool retain_costly = !trims && runtime.CanReportMemoryUsage() &&
                               total_used_memory < memory_levels.emergency;
    bool saw_all = true;
    const auto Cleanup = [this, &saw_all, &num_iterations, &max_visits, &cheap_overlap_budget,
                          &high_priority_mode, &aggressive_mode, &evicted_bytes, &ticks_to_destroy,
                          retain_costly, trims, now](ImageId image_id) {
        if ((num_iterations == 0 && cheap_overlap_budget == 0) || max_visits == 0)
        {
            saw_all = false;
            return true;
        }
        --max_visits;
        // A table touches its images in batches. Protect just its live references, so a
        // change in memory pressure need not wait for a full sweep to evict unrelated images.
        const auto recently_used = [&](const RuntimeTableState& state) {
            return frame_tick - state.prepared_frame <= ticks_to_destroy && state.Uses(image_id);
        };
        if (recently_used(graphics_runtime_table) || recently_used(compute_runtime_table)) {
            return false;
        }
        Image & image = slot_images[image_id];
        if (True(image.flags & ImageFlagBits::IsDecoding))
        {
            // This image is still being decoded, deleting it will invalidate the slot
            // used by the async decoder thread.
            return false;
        }
        if (True(image.flags & ImageFlagBits::CostlyLoad) &&
            (!aggressive_mode ||
             (retain_costly && frame_tick - lru_cache.GetTick(image.lru_index) < COSTLY_KEEP_TICKS)))
        {
            return false;
        }
        if (gc_readback_ids.contains(image_id))
        {
            return false;
        }
        const bool is_bad_overlap = True(image.flags & ImageFlagBits::BadOverlap);
        // A stale GpuModified image that has not been touched for ticks_to_destroy and is
        // completely covered by a newer GpuModified alias in VRAM (common with dynamic
        // resolution scaling in games like Luigi's Mansion 3) holds no unique data and
        // would otherwise accumulate forever on large-VRAM devices where high_priority_mode
        // is never reached, causing O(N^2) SynchronizeAliases copies.
        bool is_superseded_alias = false;
        if (!is_bad_overlap && image.info.resources.levels == 1 &&
            !image.aliased_images.empty() &&
            True(image.flags & ImageFlagBits::GpuModified) &&
            False(image.flags & ImageFlagBits::CpuModified))
        {
            for (const AliasedImage & aliased : image.aliased_images)
            {
                const ImageBase & other = slot_images[aliased.id];
                if (other.modification_tick <= image.modification_tick ||
                    False(other.flags & ImageFlagBits::GpuModified) ||
                    True(other.flags & ImageFlagBits::Sparse))
                {
                    continue;
                }
                for (const ImageCopy & c : aliased.copies)
                {
                    if (c.dst_offset.x == 0 && c.dst_offset.y == 0 && c.dst_offset.z == 0 &&
                        c.dst_subresource.base_level == 0 && c.dst_subresource.base_layer == 0 &&
                        c.dst_subresource.num_layers >= image.info.resources.layers &&
                        c.extent.width >= image.info.size.width &&
                        c.extent.height >= image.info.size.height &&
                        c.extent.depth >= image.info.size.depth)
                    {
                        is_superseded_alias = true;
                        break;
                    }
                }
                if (is_superseded_alias)
                {
                    break;
                }
            }
        }
        const bool holds_gpu_writes = True(image.flags & ImageFlagBits::GpuModified) &&
                                      False(image.flags & ImageFlagBits::CpuModified);
        const bool is_cheap_evict =
            is_superseded_alias ||
            (is_bad_overlap && (!holds_gpu_writes || IsCoveredByNewerWrites(image_id, image)));
        const bool must_download = image.IsSafeDownload() && !is_cheap_evict;
        // Without memory pressure, only the overlapping images dynamic resolution leaves behind
        // are worth a readback
        if (!high_priority_mode && !is_cheap_evict && holds_gpu_writes && !(is_bad_overlap && must_download))
        {
            return false;
        }
        // The guest memory does not have what these images hold, and they can not be read back: only
        // a lack of video memory is worth losing it, not a request of the system
        if (trims && total_used_memory < memory_levels.critical && !is_cheap_evict &&
            holds_gpu_writes && !must_download)
        {
            return false;
        }
        if (is_cheap_evict)
        {
            if (cheap_overlap_budget == 0)
            {
                return false;
            }
            --cheap_overlap_budget;
        }
        else
        {
            if (num_iterations == 0)
            {
                return false;
            }
            --num_iterations;
        }
        if (must_download && QueueGCReadback(image_id))
        {
            return false;
        }
        // The collector may run while another channel is bound. Write the contents back to
        // the address space the image belongs to; nothing can read them once it is gone.
        Tegra::MemoryManager * const image_gpu_memory =
            must_download ? ImageGpuMemory(image) : nullptr;
        if (image_gpu_memory)
        {
            if (!high_priority_mode)
            {
                return false;
            }
            if constexpr (SUPPORTS_ASYNC_GC)
            {
                // The readback queue is full, or too small for this image
                const bool fits_in_queue = image.unswizzled_size_bytes > 0 &&
                                           image.unswizzled_size_bytes <= GC_READBACK_LIMIT;
                if (!(now && !fits_in_queue) &&
                    !memory_levels.MayWaitForReadback(total_used_memory, fits_in_queue))
                {
                    return false;
                }
            }
            AsyncBuffer map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
            const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
            image.DownloadMemory(map, copies);
            runtime.Finish();
            NewerOverlapGuard guard{*this, image_id, image, image.gpu_write_tick};
            if (!guard.Covered())
            {
                WriteBackImage(*image_gpu_memory, image, copies, map.mapped_span);
            }
        }
        evicted_bytes += ImageTrackedBytes(image);
        if (IsMemoryProfileEnabled())
        {
            eviction_reuploads.RecordEviction(image.cpu_addr, image.guest_size_bytes);
        }
        if (True(image.flags & ImageFlagBits::Tracked))
        {
            UntrackImage(image, image_id);
        }
        UnregisterImage(image_id);
        DeleteImage(image_id, image.scale_tick > frame_tick + 5, &gc_removed_views, true);
        if (!trims && total_used_memory < memory_levels.critical)
        {
            if (aggressive_mode)
            {
                // Sink the aggresiveness.
                num_iterations >>= 2;
                aggressive_mode = false;
                return false;
            }
            if (high_priority_mode && total_used_memory < memory_levels.expected)
            {
                num_iterations >>= 1;
                high_priority_mode = false;
            }
        }
        return false;
    };

    // A long prefix of decoding, costly or GPU-modified textures can exceed
    // the visit budget indefinitely. Resume each pass independently so that
    // the aggressive pass still considers the oldest costly textures first.
    Configure(false);
    if (trims && total_used_memory < memory_levels.critical)
    {
        lru_cache.template ScanBelow<0>(memory_trim.LastTick(), Cleanup);
    }
    else if (frame_tick > ticks_to_destroy)
    {
        lru_cache.template ScanBelow<0>(frame_tick - ticks_to_destroy, Cleanup);
    }

    // If pressure is still too high, prune aggressively.
    if (!trims && total_used_memory >= memory_levels.critical)
    {
        Configure(true);
        if (frame_tick > ticks_to_destroy)
        {
            lru_cache.template ScanBelow<1>(frame_tick - ticks_to_destroy, Cleanup);
        }
    }

    if constexpr (SUPPORTS_ASYNC_GC)
    {
        if (gc_readbacks.size() > queued_before)
        {
            runtime.Flush();
        }
    }
    InvalidateCollectedImages();
    if (trims)
    {
        memory_trim.AddBytes(evicted_bytes);
        if (!now && memory_trim.EndPass(saw_all && evicted_bytes == 0 && gc_readbacks.empty()))
        {
            const uint64_t trimmed_bytes = memory_trim.Stop();
            LOG_INFO(HW_GPU, "Textures given back to the system: {} MiB", trimmed_bytes >> 20);
        }
    }
    return evicted_bytes;
}

template <class P>
void TextureCache<P>::TrimMemory(bool now)
{
    memory_trim.Start(frame_tick);
    if (!now || !memory_trim.IsActive())
    {
        return;
    }
    uint64_t evicted_bytes = 0;
    do
    {
        // The readbacks go through a queue: each pass fills it again until nothing is left
        evicted_bytes = RunGarbageCollector(true);
        runtime.Finish();
        const uint64_t read_back_bytes = FinishGCReadbacks(true);
        memory_trim.AddBytes(read_back_bytes);
        evicted_bytes += read_back_bytes;
        // The first pass starts where the last collection stopped: the one after it sees the whole list
    } while (!memory_trim.EndPass(evicted_bytes == 0));
    sentenced_framebuffers.Tick(true);
    sentenced_image_view.Tick(true);
    sentenced_images.Tick(true);
    const uint64_t trimmed_bytes = memory_trim.Stop();
    LOG_INFO(HW_GPU, "Textures given back to the system: {} MiB", trimmed_bytes >> 20);
}

template <class P>
void TextureCache<P>::TickFrame()
{
    view_content_signal.Raise();
    ++runtime_table_epoch;
    // Reclaim GPU-completed retired resources before checking GC pressure.
    const bool near_memory_limit = total_used_memory > memory_levels.minimum;
    sentenced_framebuffers.Tick(near_memory_limit);
    sentenced_image_view.Tick(false);
    sentenced_images.Tick(false);
    const bool reports_usage = runtime.CanReportMemoryUsage();
    if (reports_usage)
    {
        const uint64_t driver_usage = runtime.GetDeviceMemoryUsage();
        if constexpr (HAS_DEVICE_MEMORY_INFO)
        {
            // The limit of a card follows what other programs take of it
            const uint64_t limit = runtime.GetDeviceLocalMemory();
            memory_levels = MemoryBudget::From(limit, MEMORY_FLOOR);
            if (memory_usage)
            {
                memory_usage->SetDeviceLimit(limit);
            }
        }
        total_used_memory =
            memory_usage ? memory_usage->BeginFrameDriverUsage(driver_usage) : driver_usage;
    }
    else
    {
        if constexpr (requires { runtime.DimensionsMemoryUsage(); })
        {
            // Device totals already include these images. Only adjust the fallback estimate.
            dimensions_memory = runtime.DimensionsMemoryUsage();
        }
        if constexpr (requires { runtime.SystemMemoryShortage(); })
        {
            system_shortage = runtime.SystemMemoryShortage();
        }
        const uint64_t estimated = tracked_texture_bytes + dimensions_memory + system_shortage;
        total_used_memory = memory_usage ? memory_usage->SetTextureBytes(estimated) : estimated;
    }
    UpdateRuntimeTableTouchFrames();
    const bool collects = total_used_memory > memory_levels.minimum || memory_trim.IsActive();
    if (collects || !gc_readbacks.empty())
    {
        // Readbacks already queued end even when memory is no longer short
        const uint64_t evicted_bytes = collects ? RunGarbageCollector() : FinishGCReadbacks();
        if (memory_usage)
        {
            if (reports_usage)
            {
                if (evicted_bytes != 0)
                {
                    total_used_memory = memory_usage->FinishEvictionPass(
                        runtime.GetDeviceMemoryUsage(), evicted_bytes);
                }
            }
            else
            {
                total_used_memory =
                    memory_usage->SetTextureBytes(tracked_texture_bytes + dimensions_memory +
                                                  system_shortage);
            }
        }
    }
    TickAsyncDecode();

    runtime.TickFrame();
    ++frame_tick;

    MaintainScratch(swizzle_data_buffer, 8_MiB, swizzle_scratch_small_frames,
                     peak_swizzle_scratch_bytes);
    MaintainScratch(unswizzle_data_buffer, 4_MiB, unswizzle_scratch_small_frames,
                     peak_unswizzle_scratch_bytes);

    // Optional, coarse diagnostics. The normal render path performs no formatting
    // or clock reads. The peaks describe retained scratch, not total process RAM.
    if (IsMemoryProfileEnabled() && frame_tick % 300 == 0) {
        const EvictionReuploadCounter::Stats gc_stats = eviction_reuploads.GetStats();
        LOG_INFO(HW_GPU,
                 "Texture memory: device_used_mib={} tracked_mib={} evictions={} reuploads={} "
                 "reupload_mib={} swizzle_mib={} unswizzle_mib={} peak_swizzle_mib={} "
                 "peak_unswizzle_mib={}",
                 total_used_memory / 1_MiB, tracked_texture_bytes / 1_MiB, gc_stats.evictions,
                 gc_stats.reuploads, gc_stats.reuploaded_bytes / 1_MiB,
                 swizzle_data_buffer.capacity() / 1_MiB,
                 unswizzle_data_buffer.capacity() / 1_MiB,
                 peak_swizzle_scratch_bytes / 1_MiB,
                 peak_unswizzle_scratch_bytes / 1_MiB);
    }

    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS)
    {
        for (AsyncBuffer & buffer : async_buffers_death_ring)
        {
            runtime.FreeDeferredStagingBuffer(buffer);
        }
        async_buffers_death_ring.clear();
    }
}

template <class P>
const typename P::ImageView & TextureCache<P>::GetImageView(ImageViewId id) const noexcept
{
    return slot_image_views[id];
}

template <class P>
typename P::ImageView & TextureCache<P>::GetImageView(ImageViewId id) noexcept
{
    return slot_image_views[id];
}

template <class P>
typename P::ImageView & TextureCache<P>::GetImageView(uint32_t index) noexcept
{
    // Visiting can delete the view; the fill visits again until it stays
    std::array<ImageViewInOut, 1> views{{{.index = index}}};
    FillGraphicsImageViews<false>(views);
    return slot_image_views[views[0].id];
}

template <class P>
void TextureCache<P>::MarkModification(ImageId id)
{
    MarkModification(slot_images[id], id);
}

template <class P>
template <bool has_blacklists>
void TextureCache<P>::FillGraphicsImageViews(std::span<ImageViewInOut> views)
{
    FillImageViews<has_blacklists>(channel_state->graphics_image_table,
                                   channel_state->graphics_image_view_ids, views);
}

template <class P>
void TextureCache<P>::ResetBlacklistedScaleRatings(std::span<const ImageViewInOut> views)
{
    for (const ImageViewInOut & view : views)
    {
        if (view.blacklist && view.id != NULL_IMAGE_VIEW_ID)
        {
            slot_images[slot_image_views[view.id].image_id].scale_rating = 0;
        }
    }
}

template <class P>
const RuntimeTextureTable& TextureCache<P>::PrepareGraphicsTextureTable(
    uint32_t images, uint32_t samplers, bool render_targets_changed)
{
    RuntimeTableState& state = graphics_runtime_table;
    DescriptorTable<TICEntry>& tic_table = channel_state->graphics_image_table;
    DescriptorTable<TSCEntry>& tsc_table = channel_state->graphics_sampler_table;
    const bool new_channel = state.channel != channel_state;
    // Pipelines asking for fewer entries reuse the larger snapshot instead of shrinking it.
    const size_t image_count = std::min(std::max<size_t>(images, new_channel ? 0 : state.tics.size()),
                                        static_cast<size_t>(tic_table.Limit()) + 1);
    const size_t sampler_count =
        std::min(std::max<size_t>(samplers, new_channel ? 0 : state.tscs.size()),
                 static_cast<size_t>(tsc_table.Limit()) + 1);
    const GraphicsTables tables = CurrentGraphicsTables();
    TrackRuntimeDescriptorTables(tables.images, image_count, tables.samplers, sampler_count,
                                 gpu_memory->MappingGeneration());
    PrepareRuntimeTable(state, tic_table, tsc_table, channel_state->graphics_image_view_ids,
                        tables.images, tables.samplers, image_count, sampler_count,
                        runtime_tables_tracked,
                        render_targets_changed ||
                            graphics->dirty.flags[VideoCommon::Dirty::RenderTargets]);
    return state.table;
}

template <class P>
const RuntimeTextureTable& TextureCache<P>::PrepareComputeTextureTable(
    const VideoCommon::IR::ComputeCommand& dispatch, uint32_t images, uint32_t samplers)
{
    RuntimeTableState& state = compute_runtime_table;
    DescriptorTable<TICEntry>& tic_table = channel_state->compute_image_table;
    DescriptorTable<TSCEntry>& tsc_table = channel_state->compute_sampler_table;
    const bool new_channel = state.channel != channel_state;
    const size_t image_count = std::min(std::max<size_t>(images, new_channel ? 0 : state.tics.size()),
                                        static_cast<size_t>(tic_table.Limit()) + 1);
    const size_t sampler_count =
        std::min(std::max<size_t>(samplers, new_channel ? 0 : state.tscs.size()),
                 static_cast<size_t>(tsc_table.Limit()) + 1);
    // Writes to the tracked graphics tables bump runtime_table_epoch, and so does every frame.
    // When compute reads the same memory, an unchanged epoch means unchanged entries.
    // Otherwise the guest bytes are compared on each dispatch.
    const bool tracked = runtime_tables_tracked && runtime_tracked_channel == channel_state &&
                         runtime_tracked_tic_addr == dispatch.texture_table &&
                         runtime_tracked_tsc_addr == dispatch.sampler_table &&
                         runtime_tracked_mapping_generation == gpu_memory->MappingGeneration() &&
                         image_count <= runtime_tracked_tic_count &&
                         sampler_count <= runtime_tracked_tsc_count;
    // A dispatch ends the render pass: nothing is gained by leaving a stale alias
    PrepareRuntimeTable(state, tic_table, tsc_table, channel_state->compute_image_view_ids,
                        dispatch.texture_table, dispatch.sampler_table, image_count, sampler_count,
                        tracked, true);
    return state.table;
}

template <class P>
void TextureCache<P>::PrepareRuntimeTable(RuntimeTableState& state,
                                          DescriptorTable<TICEntry>& tic_table,
                                          DescriptorTable<TSCEntry>& tsc_table,
                                          std::span<ImageViewId> cached_view_ids,
                                          GPUVAddr tic_addr, GPUVAddr tsc_addr, size_t image_count,
                                          size_t sampler_count, bool tracked, bool targets_dirty)
{
    const uint64_t mapping_generation = gpu_memory->MappingGeneration();
    const bool new_channel = state.channel != channel_state;
    const bool mapping_changed = new_channel || state.mapping_generation != mapping_generation;
    // Games keep one copy of their tables per frame in flight. A table that moved is compared,
    // and nothing is resolved again when the copies are equal.
    const bool moved = state.tic_addr != tic_addr || state.tsc_addr != tsc_addr;
    const bool same_size = image_count == state.tics.size();
    bool tics_changed = false;
    bool tscs_changed = false;
    if (mapping_changed || moved || !tracked || state.snapshot_epoch != runtime_table_epoch ||
        !same_size || sampler_count != state.tscs.size()) {
        tics_changed = tic_table.UpdateSnapshot(image_count, state.tics, state.tic_scratch,
                                                &state.stale_entries);
        tscs_changed = tsc_table.UpdateSnapshot(sampler_count, state.tscs, state.tsc_scratch);
        state.snapshot_epoch = runtime_table_epoch;
        state.channel = channel_state;
        state.tic_addr = tic_addr;
        state.tsc_addr = tsc_addr;
    }

    RuntimeTextureTable& table = state.table;
    bool changed = new_channel;
    if (new_channel || tscs_changed) {
        changed |= table.samplers.size() != state.tscs.size();
        table.samplers.resize(state.tscs.size());
        for (size_t index = 0; index < state.tscs.size(); ++index) {
            const SamplerId id = FindSampler(state.tscs[index]);
            changed |= table.samplers[index] != id;
            table.samplers[index] = id;
        }
    }

    // Speculatively preparing the whole bindless table must not copy from active render
    // targets mid-pass (which splits the render pass on every draw for stale dynamic-res
    // aliases). Deferred aliases are synced as soon as the render targets change, and at
    // the first draw of each frame, so a target that stays bound cannot keep them stale.
    struct DeferBoundRtGuard {
        bool& defer_flag;
        bool prev_defer;
        bool& preparing_flag;
        ~DeferBoundRtGuard() {
            defer_flag = prev_defer;
            preparing_flag = false;
        }
    } defer_guard{defer_bound_rt_aliases, defer_bound_rt_aliases, preparing_runtime_table};
    preparing_runtime_table = true;
    defer_bound_rt_aliases = !targets_dirty && state.prepared_frame == frame_tick;

    bool resolve_all = mapping_changed || !same_size || table.views.size() != state.tics.size();
    bool resolved_all = false;
    // A second pipeline layout can still need the previous delta on an unchanged draw.
    bool updating_entries = false;
    do {
        has_deleted_images = false;
        if (!resolve_all && state.view_epoch != image_view_epoch) {
            resolve_all = !FindRemovedRuntimeEntries(state);
        }
        if (resolve_all) {
            resolved_all = true;
            ResolveRuntimeTable(state, tic_table, cached_view_ids, mapping_changed);
            resolve_all = false;
        } else {
            if (!updating_entries && !state.stale_entries.empty()) {
                table.changed_entries.clear();
                updating_entries = true;
            }
            if (ResolveStaleRuntimeEntries(state, tic_table, cached_view_ids)) {
                PrepareRuntimeImages(state, targets_dirty);
            }
        }
    } while (has_deleted_images || state.view_epoch != image_view_epoch);
    state.mapping_generation = mapping_generation;
    if (resolved_all || updating_entries) {
        table.images.clear();
        for (uint32_t index = 0; index < table.views.size(); ++index) {
            if (table.views[index] != NULL_IMAGE_VIEW_ID) {
                table.images.push_back({index, table.views[index]});
            }
        }
    }
    // A recycled view slot can have the same ID while holding a different Vulkan view.
    const bool all_changed = changed || resolved_all;
    if (all_changed || updating_entries) {
        table.changed_since = table.version;
        ++table.version;
        if (all_changed) {
            table.changed_since = table.version;
            table.changed_entries.clear();
        }
    }
}

template <class P>
void TextureCache<P>::SetRuntimeEntry(RuntimeTableState& state, uint32_t index, ImageViewId view_id)
{
    state.table.views[index] = view_id;
    ImageId image_id{};
    if (view_id != NULL_IMAGE_VIEW_ID && !slot_image_views[view_id].IsBuffer()) {
        image_id = slot_image_views[view_id].image_id;
    }
    // The old image can be deleted already: only its slot is used
    const ImageId old_id = std::exchange(state.entry_images[index], image_id);
    if (image_id) {
        if (image_id.index >= state.image_references.size()) {
            state.image_references.resize(static_cast<size_t>(image_id.index) + 1);
        }
        if (state.image_references[image_id.index]++ == 0) {
            state.images.push_back(image_id);
            const Image& image = slot_images[image_id];
            if (image.info.num_samples != 1 && !image.overlapping_images.empty()) {
                state.msaa_images.push_back(image_id);
            }
        }
    }
    if (old_id) {
        --state.image_references[old_id.index];
    }
}

template <class P>
void TextureCache<P>::ResolveRuntimeTable(RuntimeTableState& state,
                                          DescriptorTable<TICEntry>& tic_table,
                                          std::span<ImageViewId> cached_view_ids,
                                          bool revalidate_null)
{
    if (!defer_bound_rt_aliases) {
        state.has_deferred_rt_aliases = false;
    }
    state.view_epoch = image_view_epoch;
    state.removed_views_seen = removed_views_first + removed_views_log.size();
    // A copy can make an already visited alias dirty. Revisit it on the next draw.
    state.prepared_frame = frame_tick;
    state.cpu_modified_epoch = cpu_modified_epoch;
    state.msaa_overlap_epoch = msaa_overlap_epoch;
    state.alias_dirty_epoch = alias_dirty_epoch;
    state.dirty_aliases_seen = dirty_aliases_first + dirty_aliases_log.size();
    state.stale_entries.clear();
    state.images.clear();
    state.msaa_images.clear();
    std::ranges::fill(state.image_references, 0U);
    state.entry_images.assign(state.tics.size(), ImageId{});
    state.table.views.assign(state.tics.size(), NULL_IMAGE_VIEW_ID);
    for (uint32_t index = 0; index < state.tics.size(); ++index) {
        const uint64_t view_epoch = image_view_epoch;
        const ImageViewId id =
            VisitImageView(tic_table, cached_view_ids, index, &state.tics[index], revalidate_null);
        if (view_epoch != image_view_epoch) {
            // The views removed meanwhile, this one included, are visited again
            state.stale_entries.push_back(index);
        } else {
            SetRuntimeEntry(state, index, id);
        }
    }
}

template <class P>
bool TextureCache<P>::FindRemovedRuntimeEntries(RuntimeTableState& state)
{
    state.view_epoch = image_view_epoch;
    if (state.removed_views_seen < removed_views_first) {
        return false;
    }
    const std::span<const ImageViewId> removed =
        std::span(removed_views_log).subspan(state.removed_views_seen - removed_views_first);
    state.removed_views_seen += removed.size();
    if (removed.empty()) {
        return true;
    }
    std::vector<uint64_t>& bits = removed_views_scratch;
    const uint32_t last = std::ranges::max(removed, {}, &ImageViewId::index).index;
    bits.assign(last / 64 + 1, 0);
    for (const ImageViewId id : removed) {
        bits[id.index / 64] |= 1ULL << (id.index % 64);
    }
    std::vector<ImageViewId>& views = state.table.views;
    for (uint32_t index = 0; index < views.size(); ++index) {
        const uint32_t view = views[index].index;
        if (views[index] != NULL_IMAGE_VIEW_ID && view <= last &&
            (bits[view / 64] >> (view % 64) & 1) != 0) {
            SetRuntimeEntry(state, index, NULL_IMAGE_VIEW_ID);
            state.stale_entries.push_back(index);
        }
    }
    return true;
}

template <class P>
bool TextureCache<P>::ResolveStaleRuntimeEntries(RuntimeTableState& state,
                                                 DescriptorTable<TICEntry>& tic_table,
                                                 std::span<ImageViewId> cached_view_ids)
{
    while (!state.stale_entries.empty()) {
        const uint32_t index = state.stale_entries.back();
        const ImageViewId id =
            VisitImageView(tic_table, cached_view_ids, index, &state.tics[index], false);
        if (state.view_epoch != image_view_epoch) {
            // This view or others of the table can be gone. The entry is visited again.
            return false;
        }
        state.stale_entries.pop_back();
        SetRuntimeEntry(state, index, id);
        state.table.changed_entries.push_back(index);
    }
    // Images that left the table and came back are listed twice
    if (state.images.size() > state.table.views.size()) {
        std::ranges::sort(state.images, {}, &ImageId::index);
        const auto [first, last] = std::ranges::unique(state.images);
        state.images.erase(first, last);
        std::erase_if(state.images, [&](ImageId id) { return !state.Uses(id); });
        state.msaa_overlap_epoch = 0;
    }
    return true;
}

template <class P>
void TextureCache<P>::PrepareRuntimeImages(RuntimeTableState& state, bool targets_dirty)
{
    const bool new_frame = state.prepared_frame != frame_tick;
    const bool msaa_changed = state.msaa_overlap_epoch != msaa_overlap_epoch;
    const bool cpu_modified = state.cpu_modified_epoch != cpu_modified_epoch;
    const bool aliases_changed = state.alias_dirty_epoch != alias_dirty_epoch ||
                                 (targets_dirty && state.has_deferred_rt_aliases);
    if (!new_frame && !msaa_changed && !cpu_modified && !aliases_changed) [[likely]] {
        return;
    }
    if (!defer_bound_rt_aliases) {
        state.has_deferred_rt_aliases = false;
    }
    // Returns false when an image was deleted: the lists and the views have to be built again
    const auto prepare = [&](ImageId id) {
        // Preparation already touches the LRU for the whole frame. CPU writes,
        // newer aliases and the special MSAA overlap path can still need work.
        const Image& image = slot_images[id];
        if ((image.last_table_use_frame == frame_tick ||
             image.last_eager_use_frame == frame_tick) &&
            !image.aliases_dirty &&
            False(image.flags & ImageFlagBits::CpuModified) &&
            (image.info.num_samples == 1 || image.overlapping_images.empty())) {
            return true;
        }
        PrepareImage(id, false, false);
        return !has_deleted_images;
    };
    const uint64_t touch_frames = runtime_touch_frames;
    const uint64_t frames = state.prepared_frame > frame_tick ? touch_frames
                                                              : frame_tick - state.prepared_frame;
    const uint64_t first_modified = state.cpu_modified_epoch;
    // A copy can make an already visited alias dirty. Revisit it on the next draw.
    state.prepared_frame = frame_tick;
    state.cpu_modified_epoch = cpu_modified_epoch;
    state.alias_dirty_epoch = alias_dirty_epoch;
    if (msaa_changed) {
        state.msaa_overlap_epoch = msaa_overlap_epoch;
        state.msaa_images.clear();
        for (const ImageId id : state.images) {
            if (state.Uses(id) && slot_images[id].info.num_samples != 1 &&
                !slot_images[id].overlapping_images.empty()) {
                state.msaa_images.push_back(id);
            }
        }
    }
    // Only the images logged since the last call need work, as long as the logs go back that far
    const bool prepare_all = (cpu_modified && first_modified < cpu_modified_first) ||
                             state.dirty_aliases_seen < dirty_aliases_first;
    dirty_aliases_scratch.clear();
    if (!prepare_all) {
        dirty_aliases_scratch.assign(
            dirty_aliases_log.begin() + (state.dirty_aliases_seen - dirty_aliases_first),
            dirty_aliases_log.end());
    }
    // An image can be logged again while it is prepared, for the next call
    const uint64_t dirty_aliases_seen =
        std::exchange(state.dirty_aliases_seen, dirty_aliases_first + dirty_aliases_log.size());
    bool complete = false;
    SCOPE_EXIT {
        if (!complete) {
            // The remaining images are still to be prepared once the views are resolved again
            state.cpu_modified_epoch = first_modified;
            state.alias_dirty_epoch = 0;
            state.dirty_aliases_seen = dirty_aliases_seen;
        }
    };
    if (prepare_all) {
        for (size_t index = 0; index < state.images.size(); ++index) {
            if (state.Uses(state.images[index]) && !prepare(state.images[index])) {
                return;
            }
        }
    } else {
        if (cpu_modified) {
            for (size_t index = first_modified - cpu_modified_first;
                 index < cpu_modified_images.size(); ++index) {
                const ImageId id = cpu_modified_images[index];
                if (state.Uses(id) && !prepare(id)) {
                    return;
                }
            }
        }
    }
    for (const ImageId id : dirty_aliases_scratch) {
        if (state.Uses(id) && !prepare(id)) {
            return;
        }
    }
    for (size_t index = 0; index < state.msaa_images.size(); ++index) {
        if (state.Uses(state.msaa_images[index]) && !prepare(state.msaa_images[index])) {
            return;
        }
    }
    if (new_frame && !state.images.empty()) {
        // Only the age of the other images is left to refresh. The garbage collector looks at
        // images unused for more frames than this takes to go through the table.
        const size_t size = state.images.size();
        const size_t count =
            std::min<size_t>(size, (size / touch_frames + 1) * std::min(frames, touch_frames));
        for (size_t visited = 0; visited < count; ++visited) {
            state.next_touched_image = (state.next_touched_image + 1) % size;
            const ImageId id = state.images[state.next_touched_image];
            if (state.Uses(id) && !prepare(id)) {
                return;
            }
        }
    }
    complete = true;
}

template <class P>
void TextureCache<P>::UpdateRuntimeTableTouchFrames() noexcept
{
    const uint64_t needed = total_used_memory >= memory_levels.critical
                                ? RUNTIME_TABLE_CRITICAL_TOUCH_FRAMES
                            : total_used_memory >= memory_levels.expected
                                ? RUNTIME_TABLE_EXPECTED_TOUCH_FRAMES
                                : RUNTIME_TABLE_IDLE_TOUCH_FRAMES;
    if (needed < runtime_touch_frames) {
        runtime_touch_frames = needed;
    } else if (needed > runtime_touch_frames && frame_tick >= runtime_touch_until) {
        runtime_touch_frames = needed;
    }
    if (needed <= runtime_touch_frames) {
        runtime_touch_until = frame_tick + RUNTIME_TABLE_TOUCH_HOLD_FRAMES;
    }
}

template <class P>
void TextureCache<P>::LogCpuModifiedImage(ImageId image_id)
{
    // Tables that last read an older epoch than the log visit all of their images
    static constexpr size_t MAX_LOGGED_IMAGES = 4096;
    if (cpu_modified_images.size() == MAX_LOGGED_IMAGES) {
        cpu_modified_images.clear();
        cpu_modified_first = cpu_modified_epoch;
    }
    cpu_modified_images.push_back(image_id);
    ++cpu_modified_epoch;
}

template <class P>
void TextureCache<P>::LogDirtyAlias(ImageId image_id)
{
    static constexpr size_t MAX_LOGGED_IMAGES = 8192;
    if (dirty_aliases_log.size() == MAX_LOGGED_IMAGES) {
        // Tables prepared at each frame have seen the older half
        dirty_aliases_log.erase(dirty_aliases_log.begin(),
                                dirty_aliases_log.begin() + MAX_LOGGED_IMAGES / 2);
        dirty_aliases_first += MAX_LOGGED_IMAGES / 2;
    }
    dirty_aliases_log.push_back(image_id);
}

template <class P>
void TextureCache<P>::ForgetDirtyAliases()
{
    // One more than what the tables can have seen
    dirty_aliases_first += dirty_aliases_log.size() + 1;
    dirty_aliases_log.clear();
}

template <class P>
void TextureCache<P>::FillComputeImageViews(std::span<ImageViewInOut> views)
{
    FillImageViews<true, true>(channel_state->compute_image_table,
                               channel_state->compute_image_view_ids, views);
}

template <class P>
void TextureCache<P>::CheckFeedbackLoop(std::span<const ImageViewInOut> views)
{
    // The setting skips the loops a game does not ask for, not the reads after its barriers
    if ((!videoSettings.barrier_feedback_loops && !runtime.IsReadBarrierPending()) || views.empty())
    {
        return;
    }

    // Only writes since the last barrier can be missing from sampled reads, and they went to
    // the current render targets: the render pass changes when they change.
    const uint64_t written_tick = runtime.AttachmentBarrierTick() + 1;
    if (last_rt_written_tick != written_tick)
    {
        return;
    }

    const bool requires_barrier = [&] {
        const bool same_fb = last_framebuffer_id &&
                             last_rt_written_framebuffer == last_framebuffer_id &&
                             last_framebuffer_key == render_targets;
        // A new writer invalidates the set in MarkRenderTargetsWritten. Image registration
        // changes alias membership, and view retirement can recycle a numeric slot.
        if (!same_fb || !attachment_dependencies.Reuse(image_structure_epoch, image_view_epoch))
        {
            attachment_dependencies.Reset(image_structure_epoch, image_view_epoch, same_fb);
            const auto add_target = [&](ImageViewId target_id) {
                if (!target_id)
                {
                    return;
                }
                const ImageId id = slot_image_views[target_id].image_id;
                const ImageBase & image = slot_images[id];
                if (image.attachment_write_tick != written_tick)
                {
                    return;
                }
                attachment_dependencies.targets[attachment_dependencies.count++] = target_id;
                attachment_dependencies.Include(id.index);
                for (const AliasedImage & alias : image.aliased_images)
                {
                    attachment_dependencies.Include(alias.id.index);
                }
            };
            if (same_fb)
            {
                for (uint32_t mask = last_rt_written_color_mask; mask != 0; mask &= mask - 1)
                {
                    add_target(render_targets.color_buffer_ids[std::countr_zero(mask)]);
                }
            }
            else
            {
                for (const ImageViewId id : render_targets.color_buffer_ids)
                {
                    add_target(id);
                }
            }
            if (!same_fb || last_rt_written_depth)
            {
                add_target(render_targets.depth_buffer_id);
            }
        }
        if (attachment_dependencies.count == 0)
        {
            return false;
        }
        const std::span targets{attachment_dependencies.targets.data(), attachment_dependencies.count};
        const auto overlaps = [&](const ImageViewBase & lhs, const ImageViewBase & rhs) {
            if (lhs.image_id != rhs.image_id)
            {
                const std::vector<AliasedImage> & aliases = slot_images[rhs.image_id].aliased_images;
                if (aliases.empty())
                {
                    return false;
                }
                for (const AliasedImage & alias : aliases)
                {
                    if (alias.id == lhs.image_id)
                    {
                        return true;
                    }
                }
                return false;
            }
            // Slices of 3D images are not described by the layer range
            if (slot_images[lhs.image_id].info.type == ImageType::e3D)
            {
                return true;
            }
            const SubresourceRange & a = lhs.range;
            const SubresourceRange & b = rhs.range;
            return a.base.level < b.base.level + b.extent.levels &&
                   b.base.level < a.base.level + a.extent.levels &&
                   a.base.layer < b.base.layer + b.extent.layers &&
                   b.base.layer < a.base.layer + a.extent.layers;
        };
        // Large bindless arrays repeat their views, often back to back
        ImageViewId last_checked{};
        for (const ImageViewInOut & view : views)
        {
            // A whole texture table usually holds the render targets too
            if (!view.id || view.is_table || view.dimensions_only || view.id == last_checked)
            {
                continue;
            }
            last_checked = view.id;
            const ImageViewBase & sampled = slot_image_views[view.id];
            const ImageId sampled_id = sampled.image_id;
            if (!sampled_id || !attachment_dependencies.MayRead(sampled_id.index)) [[likely]]
            {
                continue;
            }
            for (const ImageViewId target : targets)
            {
                if (overlaps(sampled, slot_image_views[target]))
                {
                    return true;
                }
            }
        }
        return false;
    }();

    if (requires_barrier)
    {
        runtime.BarrierFeedbackLoop();
    }
}

template <class P>
bool TextureCache<P>::DeferReadBarrier()
{
    if (last_rt_written_tick != runtime.AttachmentBarrierTick() + 1)
    {
        return false;
    }
    runtime.DeferReadBarrier();
    return true;
}

namespace {
// Sparse images need both stages of translation, even when the first page is mapped.
template <typename GpuMemory, typename DeviceMemory>
void RecordImageAccess(Coherence::PhysicalDependencyTracker& deps, GpuMemory* gpu,
                       DeviceMemory& device, const ImageBase& image,
                       Coherence::AccessIntent intent, Coherence::AccessStage stage,
                       Coherence::ResourceRef resource, Coherence::ImageSubresource sub = {},
                       Coherence::WriteCertainty certainty = Coherence::WriteCertainty::PossiblePartial)
{
    Coherence::PhysicalInterval range{0, image.guest_size_bytes};
    const ImageInfo & info = image.info;
    if (sub.HasBounds() && (info.type == ImageType::e1D || info.type == ImageType::e2D) &&
        info.resources.levels > 0 && info.resources.layers > 0 &&
        static_cast<size_t>(info.resources.levels) <= image.mip_level_offsets.size())
    {
        range = Coherence::ImageByteBounds(
            image.guest_size_bytes, info.layer_stride, static_cast<uint32_t>(info.resources.layers),
            std::span<const uint32_t>{image.mip_level_offsets}.first(static_cast<size_t>(info.resources.levels)), sub);
    }
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        deps.AddDeviceAccess(device, image.cpu_addr + range.begin, range.Size(), intent, stage,
                             resource, sub, certainty);
    }
    else if (gpu)
    {
        deps.AddGuestAccess(*gpu, device, image.gpu_addr + range.begin, range.Size(), intent, stage,
                            resource, sub, Coherence::WriteCertainty::PossiblePartial);
    }
    else
    {
        deps.AddUnknownAccess(intent, stage, resource);
    }
}

inline Coherence::ImageSubresource MakeDependencySubresource(
    const ImageBase & image, int32_t base_level, int32_t level_count, int32_t base_layer, int32_t layer_count,
    std::uint8_t aspect_mask = 0) noexcept
{
    const int32_t img_levels = std::max<int32_t>(image.info.resources.levels, 1);
    const int32_t img_layers = std::max<int32_t>(image.info.resources.layers, 1);
    if (level_count <= 0 || layer_count <= 0 || base_level < 0 || base_layer < 0 ||
        base_level > img_levels - level_count || base_layer > img_layers - layer_count ||
        img_levels > std::numeric_limits<uint16_t>::max() || img_layers > std::numeric_limits<uint16_t>::max())
    {
        return {};
    }
    const int32_t eff_levels = level_count;
    const int32_t eff_layers = layer_count;
    const bool partial_depth_stencil =
        aspect_mask == static_cast<std::uint8_t>(Coherence::ImageAspectBits::Depth) ||
        aspect_mask == static_cast<std::uint8_t>(Coherence::ImageAspectBits::Stencil);
    if (image.info.type == ImageType::e3D ||
        (base_level <= 0 && eff_levels >= img_levels && base_layer <= 0 &&
         eff_layers >= img_layers && !partial_depth_stencil))
    {
        return Coherence::ImageSubresource{};
    }
    Coherence::ImageSubresource sub{};
    sub.base_level = static_cast<std::uint16_t>(std::max<int32_t>(base_level, 0));
    sub.level_count = static_cast<std::uint16_t>(eff_levels);
    sub.base_layer = static_cast<std::uint16_t>(std::max<int32_t>(base_layer, 0));
    sub.layer_count = static_cast<std::uint16_t>(eff_layers);
    sub.aspect_mask = aspect_mask;
    return sub;
}
} // namespace

template <class P>
void TextureCache<P>::RecordClearAccesses(uint64_t tick, const VideoCommon::IR::ClearCommand & clear)
{
    if (!coherence_manager || !coherence_manager->DependenciesEnabled()) [[likely]]
    {
        return;
    }
    Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
    const uint64_t map_gen = coherence_manager->MappingGeneration();
    Coherence::ScopedDependencyCommand cmd(
        &deps, Coherence::CommandDescriptor{
                   .kind = Coherence::CommandClass::Clear,
                   .tick = tick,
                   .mapping_gen = map_gen,
                   .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
               });
    const auto record_target = [&](ImageViewId view_id, std::uint8_t aspect_mask,
                                   Coherence::AccessStage stage) {
        if (!view_id)
        {
            return;
        }
        const ImageViewBase & view = slot_image_views[view_id];
        const ImageBase & image = slot_images[view.image_id];
        const Coherence::ImageSubresource sub = MakeDependencySubresource(
            image, view.range.base.level, view.range.extent.levels,
            view.range.base.layer + static_cast<int32_t>(clear.layer),
            clear.layer_count != 0 ? static_cast<int32_t>(clear.layer_count) : view.range.extent.layers,
            aspect_mask);
        RecordImageAccess(
            deps, gpu_memory, device_memory, image,
            // A whole render area can still cover only part of the underlying storage.
            Coherence::AccessIntent::ReadWrite,
            stage,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                   .id = image.resource_uid.Get(),
                                   .version = image.modification_tick,
                                   .mapping_gen = map_gen},
            sub, Coherence::WriteCertainty::PossiblePartial);
    };
    if (clear.color_mask && clear.target < ir_draw->targets->output_slots.size())
    {
        const size_t slot = ir_draw->targets->output_slots[clear.target];
        if (slot < render_targets.color_buffer_ids.size())
        {
            record_target(render_targets.color_buffer_ids[slot],
                          static_cast<std::uint8_t>(Coherence::ImageAspectBits::Color),
                          Coherence::AccessStage::RenderTarget);
        }
    }
    if (clear.depth || clear.stencil)
    {
        std::uint8_t mask = 0;
        if (clear.depth)
        {
            mask |= static_cast<std::uint8_t>(Coherence::ImageAspectBits::Depth);
        }
        if (clear.stencil)
        {
            mask |= static_cast<std::uint8_t>(Coherence::ImageAspectBits::Stencil);
        }
        record_target(render_targets.depth_buffer_id, mask, Coherence::AccessStage::DepthStencil);
    }
}

template <class P>
void TextureCache<P>::RecordImageTransferAccesses(uint64_t tick, ImageId image_id, const Image & image,
                                                  const SubresourceLayers & subresource,
                                                  GPUVAddr buffer, uint64_t size, bool upload)
{
    if (!coherence_manager || !coherence_manager->DependenciesEnabled()) [[likely]]
    {
        return;
    }
    Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
    const uint64_t map_gen = coherence_manager->MappingGeneration();
    Coherence::ScopedDependencyCommand cmd(
        &deps, Coherence::CommandDescriptor{
                   .kind = Coherence::CommandClass::ImageTransfer,
                   .tick = tick,
                   .mapping_gen = map_gen,
                   .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
               });
    const Coherence::ImageSubresource sub = MakeDependencySubresource(
        image, subresource.base_level, 1, subresource.base_layer, subresource.num_layers);
    RecordImageAccess(
        deps, gpu_memory, device_memory, image,
        upload ? Coherence::AccessIntent::ReadWrite : Coherence::AccessIntent::Read,
        Coherence::AccessStage::Transfer,
        Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                               .id = image.resource_uid.Get(),
                               .version = image.modification_tick,
                               .mapping_gen = map_gen},
        sub, Coherence::WriteCertainty::PossiblePartial);
    if (gpu_memory)
    {
        deps.AddGuestAccess(
            *gpu_memory, device_memory, buffer, size,
            // Preserve the producer of pitch gaps and untouched packed aspects.
            upload ? Coherence::AccessIntent::Read : Coherence::AccessIntent::ReadWrite,
            Coherence::AccessStage::Transfer, {}, {}, Coherence::WriteCertainty::PossiblePartial);
    }
    else
    {
        deps.AddUnknownAccess(
            upload ? Coherence::AccessIntent::Read : Coherence::AccessIntent::ReadWrite,
            Coherence::AccessStage::Transfer);
    }
}

template <class P>
void TextureCache<P>::RecordImageViewAccesses(std::span<const ImageViewInOut> views,
                                              Coherence::AccessStage sampled_stage,
                                              Coherence::AccessStage storage_stage,
                                              bool has_runtime_table)
{
    Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
    const uint64_t map_gen = coherence_manager->MappingGeneration();
    if (has_runtime_table)
    {
        deps.AddUnknownAccess(Coherence::AccessIntent::Read, sampled_stage);
    }
    for (const ImageViewInOut & v : views)
    {
        if (v.dimensions_only)
        {
            continue;
        }
        if (v.is_table)
        {
            deps.AddUnknownAccess(v.blacklist ? Coherence::AccessIntent::ReadWrite
                                              : Coherence::AccessIntent::Read,
                                  sampled_stage);
            continue;
        }
        if (!v.id || v.id == NULL_IMAGE_VIEW_ID)
        {
            continue;
        }
        const ImageViewBase & view = slot_image_views[v.id];
        if (view.IsBuffer() || !view.image_id)
        {
            continue;
        }
        const ImageBase & image = slot_images[view.image_id];
        const Coherence::ImageSubresource sub = MakeDependencySubresource(
            image, view.range.base.level, view.range.extent.levels, view.range.base.layer,
            view.range.extent.layers);
        RecordImageAccess(
            deps, gpu_memory, device_memory, image,
            v.blacklist ? Coherence::AccessIntent::ReadWrite : Coherence::AccessIntent::Read,
            v.blacklist ? storage_stage : sampled_stage,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                   .id = image.resource_uid.Get(),
                                   .version = image.modification_tick,
                                   .mapping_gen = map_gen},
            sub, Coherence::WriteCertainty::PossiblePartial);
    }
}

template <class P>
void TextureCache<P>::RecordGraphicsImageAccesses(std::span<const ImageViewInOut> views,
                                                  uint32_t color_write_mask, bool depth_read,
                                                  bool depth_write, bool has_runtime_table)
{
    if (!coherence_manager || !coherence_manager->DependenciesEnabled()) [[likely]]
    {
        return;
    }
    Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
    const uint64_t map_gen = coherence_manager->MappingGeneration();
    RecordImageViewAccesses(views, Coherence::AccessStage::Texture, Coherence::AccessStage::Storage,
                            has_runtime_table);
    for (size_t i = 0; i < render_targets.color_buffer_ids.size(); ++i)
    {
        const ImageViewId target_id = render_targets.color_buffer_ids[i];
        if (!target_id || target_id == NULL_IMAGE_VIEW_ID)
        {
            continue;
        }
        const ImageViewBase & view = slot_image_views[target_id];
        if (!view.image_id)
        {
            continue;
        }
        const ImageBase & image = slot_images[view.image_id];
        const Coherence::ImageSubresource sub = MakeDependencySubresource(
            image, view.range.base.level, view.range.extent.levels, view.range.base.layer,
            view.range.extent.layers,
            static_cast<std::uint8_t>(Coherence::ImageAspectBits::Color));
        const bool written = ((color_write_mask >> i) & 1U) != 0;
        RecordImageAccess(
            deps, gpu_memory, device_memory, image,
            written ? Coherence::AccessIntent::ReadWrite : Coherence::AccessIntent::Read,
            Coherence::AccessStage::RenderTarget,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                   .id = image.resource_uid.Get(),
                                   .version = image.modification_tick,
                                   .mapping_gen = map_gen},
            sub, Coherence::WriteCertainty::PossiblePartial);
    }
    if ((depth_read || depth_write) && render_targets.depth_buffer_id &&
        render_targets.depth_buffer_id != NULL_IMAGE_VIEW_ID)
    {
        const ImageViewBase & view = slot_image_views[render_targets.depth_buffer_id];
        if (view.image_id)
        {
            const ImageBase & image = slot_images[view.image_id];
            const Coherence::ImageSubresource sub = MakeDependencySubresource(
                image, view.range.base.level, view.range.extent.levels, view.range.base.layer,
                view.range.extent.layers,
                static_cast<std::uint8_t>(Coherence::ImageAspectBits::Depth) |
                    static_cast<std::uint8_t>(Coherence::ImageAspectBits::Stencil));
            RecordImageAccess(
                deps, gpu_memory, device_memory, image,
                depth_write ? Coherence::AccessIntent::ReadWrite : Coherence::AccessIntent::Read,
                Coherence::AccessStage::DepthStencil,
                Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                       .id = image.resource_uid.Get(),
                                       .version = image.modification_tick,
                                       .mapping_gen = map_gen},
                sub, Coherence::WriteCertainty::PossiblePartial);
        }
    }
}

template <class P>
void TextureCache<P>::RecordComputeImageAccesses(std::span<const ImageViewInOut> views,
                                                 bool has_runtime_table)
{
    if (!coherence_manager || !coherence_manager->DependenciesEnabled()) [[likely]]
    {
        return;
    }
    RecordImageViewAccesses(views, Coherence::AccessStage::Compute, Coherence::AccessStage::Compute,
                            has_runtime_table);
}

template <class P>
void TextureCache<P>::RecordDrawTextureAccesses(uint64_t tick, const ImageView & src_view)
{
    if (!coherence_manager || !coherence_manager->DependenciesEnabled()) [[likely]]
    {
        return;
    }
    Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
    const uint64_t map_gen = coherence_manager->MappingGeneration();
    Coherence::ScopedDependencyCommand cmd(
        &deps, Coherence::CommandDescriptor{
                   .kind = Coherence::CommandClass::DrawTexture,
                   .tick = tick,
                   .mapping_gen = map_gen,
                   .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
               });
    const auto record_view_base = [&](const ImageViewBase & view, Coherence::AccessIntent intent,
                                      Coherence::AccessStage stage) {
        if (!view.image_id)
        {
            return;
        }
        const ImageBase & image = slot_images[view.image_id];
        const Coherence::ImageSubresource sub = MakeDependencySubresource(
            image, view.range.base.level, view.range.extent.levels, view.range.base.layer,
            view.range.extent.layers);
        RecordImageAccess(
            deps, gpu_memory, device_memory, image, intent, stage,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                   .id = image.resource_uid.Get(),
                                   .version = image.modification_tick,
                                   .mapping_gen = map_gen},
            sub, Coherence::WriteCertainty::PossiblePartial);
    };
    record_view_base(src_view, Coherence::AccessIntent::Read, Coherence::AccessStage::Texture);
    if (const ImageViewId dst_id = render_targets.color_buffer_ids[0];
        dst_id && dst_id != NULL_IMAGE_VIEW_ID)
    {
        record_view_base(slot_image_views[dst_id], Coherence::AccessIntent::ReadWrite,
                         Coherence::AccessStage::RenderTarget);
    }
}

template <class P>
void TextureCache<P>::RecordPresentAccess(uint64_t tick, const ImageView & view)
{
    if (!coherence_manager || !coherence_manager->DependenciesEnabled() || !view.image_id) [[likely]]
    {
        return;
    }
    Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
    const uint64_t map_gen = coherence_manager->MappingGeneration();
    Coherence::ScopedDependencyCommand cmd(
        &deps, Coherence::CommandDescriptor{
                   .kind = Coherence::CommandClass::CpuReadback,
                   .tick = tick,
                   .mapping_gen = map_gen,
               });
    const ImageBase & image = slot_images[view.image_id];
    const Coherence::ImageSubresource sub = MakeDependencySubresource(
        image, view.range.base.level, view.range.extent.levels, view.range.base.layer,
        view.range.extent.layers);
    RecordImageAccess(
        deps, gpu_memory, device_memory, image, Coherence::AccessIntent::Read,
        Coherence::AccessStage::Host,
        Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                               .id = image.resource_uid.Get(),
                               .version = image.modification_tick,
                               .mapping_gen = map_gen},
        sub);
}

template <class P>
void TextureCache<P>::MarkRenderTargetsWritten(uint32_t color_mask, bool depth)
{
    color_mask &= (uint32_t{1} << NUM_RT) - 1U;
    if (color_mask == 0 && !depth)
    {
        return;
    }
    const uint64_t written_tick = runtime.AttachmentBarrierTick() + 1;
    if (last_rt_written_tick == written_tick && last_framebuffer_id &&
        last_rt_written_framebuffer == last_framebuffer_id &&
        last_framebuffer_key == render_targets)
    {
        const uint32_t new_colors = color_mask & ~last_rt_written_color_mask;
        const bool new_depth = depth && !last_rt_written_depth;
        if (new_colors == 0 && !new_depth) [[likely]]
        {
            return;
        }
        color_mask = new_colors;
        depth = new_depth;
        last_rt_written_color_mask |= new_colors;
        last_rt_written_depth |= new_depth;
    }
    else
    {
        last_rt_written_tick = written_tick;
        last_rt_written_framebuffer = last_framebuffer_id;
        last_rt_written_color_mask = color_mask;
        last_rt_written_depth = depth;
    }
    attachment_dependencies.Invalidate();
    const auto mark = [&](ImageViewId target_id) {
        if (target_id)
        {
            slot_images[slot_image_views[target_id].image_id].attachment_write_tick = written_tick;
        }
    };
    for (uint32_t mask = color_mask & ((uint32_t{1} << NUM_RT) - 1U); mask != 0; mask &= mask - 1)
    {
        mark(render_targets.color_buffer_ids[std::countr_zero(mask)]);
    }
    if (depth)
    {
        mark(render_targets.depth_buffer_id);
    }
}

template <class P>
void TextureCache<P>::MarkColorTargetCleared(size_t index)
{
    if constexpr (requires { runtime.CurrentTick(); })
    {
        if (const ImageViewId view_id = render_targets.color_buffer_ids[index])
        {
            slot_images[slot_image_views[view_id].image_id].host_clear_tick =
                runtime.CurrentTick();
        }
    }
}

template <class P>
typename P::Sampler * TextureCache<P>::GetGraphicsSampler(uint32_t index)
{
    return &slot_samplers[GetGraphicsSamplerId(index)];
}

template <class P>
SamplerId TextureCache<P>::GetGraphicsSamplerId(uint32_t index)
{
    DescriptorTable<TSCEntry> & table = channel_state->graphics_sampler_table;
    if (index > table.Limit())
    {
        LOG_TRACE(HW_GPU, "Invalid sampler index={}", index);
        return NULL_SAMPLER_ID;
    }
    SamplerId & id = channel_state->graphics_sampler_ids[index];
    const bool can_cache = CanUseGraphicsDescriptorCache();
    if (can_cache && table.IsClean(index) && id != CORRUPT_ID) [[likely]]
    {
        return id;
    }
    const auto [descriptor, is_new] = table.Read(index);
    if (is_new || id == CORRUPT_ID)
    {
        id = FindSampler(descriptor);
    }
    if (can_cache)
    {
        table.MarkClean(index);
    }
    return id;
}

template <class P>
SamplerId TextureCache<P>::GetComputeSamplerId(uint32_t index)
{
    if (index > channel_state->compute_sampler_table.Limit())
    {
        LOG_TRACE(HW_GPU, "Invalid sampler index={}", index);
        return NULL_SAMPLER_ID;
    }
    const auto [descriptor, is_new] = channel_state->compute_sampler_table.Read(index);
    SamplerId & id = channel_state->compute_sampler_ids[index];
    if (is_new)
    {
        id = FindSampler(descriptor);
    }
    return id;
}

template <class P>
const typename P::Sampler & TextureCache<P>::GetSampler(SamplerId id) const noexcept
{
    return slot_samplers[id];
}

template <class P>
typename P::Sampler & TextureCache<P>::GetSampler(SamplerId id) noexcept
{
    return slot_samplers[id];
}

template <class P>
typename TextureCache<P>::GraphicsTables TextureCache<P>::CurrentGraphicsTables() const
{
    const VideoCommon::IR::ResourceTablesBlock & block = *ir_draw->resource_tables;
    return {block.images, block.samplers, block.last_image, block.last_sampler};
}

template <class P>
void TextureCache<P>::SynchronizeGraphicsDescriptors()
{
    const GraphicsTables tables = CurrentGraphicsTables();
    const uint32_t tic_limit = tables.last_image;
    const uint32_t tsc_limit = tables.last_sampler;
    if (channel_state->graphics_sampler_table.Synchronize(tables.samplers, tsc_limit))
    {
        channel_state->graphics_sampler_ids.resize(tsc_limit + 1, CORRUPT_ID);
    }
    if (channel_state->graphics_image_table.Synchronize(tables.images, tic_limit))
    {
        channel_state->graphics_image_view_ids.resize(tic_limit + 1, CORRUPT_ID);
    }
    TrackGraphicsDescriptorTables(tables.images, tic_limit, tables.samplers, tsc_limit);
    const uint64_t mapping_gen = gpu_memory->MappingGeneration();
    if (clean_mapping_generation != mapping_gen) [[unlikely]]
    {
        ClearGraphicsDescriptorCleanBits();
        clean_mapping_generation = mapping_gen;
    }
    // A draw only binds its targets after it wrote its descriptors: storage must not change there
    PrepareTargetViewFormats();
}

template <class P>
void TextureCache<P>::PrepareTargetViewFormats()
{
    if constexpr (requires { runtime.LimitsViewFormats(); })
    {
        const VideoCommon::IR::DirtyState::Flags & dirty = graphics->dirty.flags;
        if (!runtime.LimitsViewFormats() || !dirty[Dirty::RenderTargets])
        {
            return;
        }
        for (size_t index = 0; index < NUM_RT; ++index)
        {
            if (dirty[Dirty::ColorBuffer0 + index] || dirty[Dirty::RenderTargetControl])
            {
                static_cast<void>(FindColorBuffer(index, nullptr));
            }
        }
    }
}

template <class P>
void TextureCache<P>::TrackGraphicsDescriptorTables(GPUVAddr tic_addr, uint32_t tic_limit,
                                                    GPUVAddr tsc_addr, uint32_t tsc_limit) {
    if (tables_checked && tracked_channel == channel_state && tracked_tic_addr == tic_addr &&
        tracked_tic_limit == tic_limit && tracked_tsc_addr == tsc_addr &&
        tracked_tsc_limit == tsc_limit) [[likely]] {
        return;
    }
    UntrackGraphicsDescriptorTables();
    view_binding_signal.Raise();
    tables_checked = true;
    tracked_channel = channel_state;
    tracked_tic_addr = tic_addr;
    tracked_tic_limit = tic_limit;
    tracked_tsc_addr = tsc_addr;
    tracked_tsc_limit = tsc_limit;
    constexpr uint64_t MAX_TABLE_BYTES = 4ULL << 20;
    constexpr uint64_t PAGE = 4096;
    bool trackable = true;
    const auto add_table = [&](GPUVAddr gpu_addr, uint64_t size) {
        if (size > MAX_TABLE_BYTES) {
            trackable = false;
            return;
        }
        const GPUVAddr end = gpu_addr + size;
        for (GPUVAddr page = gpu_addr & ~(PAGE - 1); page < end && trackable; page += PAGE) {
            const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(page);
            if (!device_addr) {
                trackable = false;
                return;
            }
            if (!table_ranges.empty() &&
                table_ranges.back().first + table_ranges.back().second == *device_addr) {
                table_ranges.back().second += PAGE;
            } else {
                table_ranges.emplace_back(*device_addr, PAGE);
            }
        }
    };
    add_table(tic_addr, (uint64_t{tic_limit} + 1) * sizeof(TICEntry));
    add_table(tsc_addr, (uint64_t{tsc_limit} + 1) * sizeof(TSCEntry));
    if (!trackable) {
        table_ranges.clear();
        return;
    }
    for (const std::pair<DAddr, size_t>& range : table_ranges) {
        device_memory.UpdatePagesCachedCount(range.first, range.second, 1);
        // Writes to pages without an image skip WriteMemory unless the filter knows the tables
        device_memory.RegisterFlushCacheRegion(range.first, range.second, CacheType::TextureCache);
    }
    tables_tracked = true;
}

template <class P>
void TextureCache<P>::UntrackGraphicsDescriptorTables() {
    if (tables_tracked) {
        for (const std::pair<DAddr, size_t>& range : table_ranges) {
            device_memory.UpdatePagesCachedCount(range.first, range.second, -1);
        }
    }
    table_ranges.clear();
    tables_tracked = false;
    tables_checked = false;
    ClearGraphicsDescriptorCleanBits();
    view_binding_signal.Raise();
}

template <class P>
bool TextureCache<P>::OverlapsDescriptorTablesGPU(GPUVAddr gpu_addr, size_t size) const noexcept {
    if (!tables_checked) {
        return false;
    }
    const auto overlaps = [&](GPUVAddr table_addr, uint64_t table_size) {
        return gpu_addr < table_addr + table_size && table_addr < gpu_addr + size;
    };
    return overlaps(tracked_tic_addr, (uint64_t{tracked_tic_limit} + 1) * sizeof(TICEntry)) ||
           overlaps(tracked_tsc_addr, (uint64_t{tracked_tsc_limit} + 1) * sizeof(TSCEntry));
}

template <class P>
void TextureCache<P>::NotifyUnsafeWrite(GPUVAddr gpu_addr, size_t size, ImageId exclude_id,
                                        bool dense_write) {
    if (size == 0) {
        return;
    }
    const bool has_tables = !table_ranges.empty() || !runtime_table_ranges.empty();
    bool bumped_tables = false;
    bool bumped_runtime = false;
    UnsafeWriteImages images;
    const auto visit_run = [&](DAddr addr, size_t range_size) {
        CollectUnsafeWriteImages(addr, range_size, exclude_id, dense_write, images);
        if (!has_tables) {
            return;
        }
        if (!bumped_tables && OverlapsDescriptorTables(addr, range_size)) {
            ClearGraphicsDescriptorCleanBits();
            view_binding_signal.Raise();
            bumped_tables = true;
        }
        if (!bumped_runtime && OverlapsRuntimeDescriptorTables(addr, range_size)) {
            ++runtime_table_epoch;
            bumped_runtime = true;
        }
    };
    // Fast path: most DMA writes target a single contiguous device memory range.
    if (gpu_memory->MaxContinuousRange(gpu_addr, size) == size) {
        if (const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr)) {
            visit_run(*device_addr, size);
            ApplyUnsafeWrite(images);
            return;
        }
    }
    // Fallback for non-contiguous GPU mappings: coalesce adjacent device-memory runs.
    constexpr GPUVAddr PAGE = 4096;
    const GPUVAddr end = gpu_addr + size;
    DAddr run_begin{};
    DAddr run_end{};
    const auto flush_run = [&] {
        if (run_end != run_begin) {
            visit_run(run_begin, run_end - run_begin);
        }
        run_begin = run_end = 0;
    };
    for (GPUVAddr addr = gpu_addr; addr < end;) {
        const GPUVAddr next = std::min<GPUVAddr>((addr & ~(PAGE - 1)) + PAGE, end);
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(addr);
        if (device_addr) {
            if (run_end != run_begin && *device_addr != run_end) {
                flush_run();
            }
            if (run_end == run_begin) {
                run_begin = *device_addr;
            }
            run_end = *device_addr + (next - addr);
        } else {
            flush_run();
        }
        addr = next;
    }
    flush_run();
    ApplyUnsafeWrite(images);
}

template <class P>
void TextureCache<P>::CollectUnsafeWriteImages(DAddr begin, size_t size, ImageId exclude_id,
                                               bool dense_write, UnsafeWriteImages& images) {
    const DAddr end = begin + size;
    ForEachImageInRegion(begin, size, [&](ImageId image_id, Image& image) {
        if (image_id == exclude_id ||
            std::ranges::find(images.overwritten, image_id) != images.overwritten.end()) {
            return;
        }
        images.overwritten.push_back(image_id);
        // A synchronous download clears GpuModified while an older async snapshot of the image
        // can still be queued: ApplyUnsafeWrite cancels those of every overwritten image.
        if (False(image.flags & ImageFlagBits::GpuModified) ||
            True(image.flags & ImageFlagBits::CpuModified)) {
            return;
        }
        // Guest memory holds the bytes of a written-over image only once it is published. When
        // the write replaces all of them, nothing else needs to reach guest memory.
        const bool replaced = dense_write && False(image.flags & ImageFlagBits::Sparse) &&
                              image.cpu_addr >= begin && image.cpu_addr_end <= end;
        if (!replaced && image.IsSafeDownload()) {
            images.publish.push_back(image_id);
        }
    });
}

template <class P>
void TextureCache<P>::ApplyUnsafeWrite(const UnsafeWriteImages& images) {
    for (const ImageId image_id : images.publish) {
        Image& image = slot_images[image_id];
        if (image.IsSafeDownload()) {
            // Unless the download of an earlier one published it already
            DownloadMemory(image.cpu_addr, image.guest_size_bytes);
        }
    }
    // Queued downloads publish without checking the image again: cancel those that would
    // overwrite the newer bytes with an older VRAM snapshot, whatever the image flags say now.
    // PollGCReadbacks drops a GC readback of a CPU-modified image on its own, without waiting
    // for the GPU here.
    CancelPendingDownloads(std::span<const ImageId>(images.overwritten));
    for (const ImageId image_id : images.overwritten) {
        MarkImageCpuModified(image_id, slot_images[image_id]);
    }
}

template <class P>
bool TextureCache<P>::OverlapsDescriptorTables(DAddr addr, size_t size) const noexcept {
    for (const std::pair<DAddr, size_t>& range : table_ranges) {
        if (addr < range.first + range.second && range.first < addr + size) {
            return true;
        }
    }
    return false;
}

template <class P>
void TextureCache<P>::TrackRuntimeDescriptorTables(GPUVAddr tic_addr, size_t tic_count,
                                                   GPUVAddr tsc_addr, size_t tsc_count,
                                                   uint64_t mapping_generation) {
    const bool same_tables = runtime_tables_tracked && runtime_tracked_channel == channel_state &&
                             runtime_tracked_tic_addr == tic_addr &&
                             runtime_tracked_tsc_addr == tsc_addr &&
                             runtime_tracked_mapping_generation == mapping_generation;
    if (same_tables) [[likely]] {
        // Tracking more entries than asked is fine. Shrinking would retrack, and invalidate
        // every cached descriptor, each time callers asking for different counts alternate.
        if (tic_count <= runtime_tracked_tic_count && tsc_count <= runtime_tracked_tsc_count) {
            return;
        }
        tic_count = std::max(tic_count, runtime_tracked_tic_count);
        tsc_count = std::max(tsc_count, runtime_tracked_tsc_count);
    }
    UntrackRuntimeDescriptorTables();
    runtime_tracked_channel = channel_state;
    runtime_tracked_tic_addr = tic_addr;
    runtime_tracked_tic_count = tic_count;
    runtime_tracked_tsc_addr = tsc_addr;
    runtime_tracked_tsc_count = tsc_count;
    runtime_tracked_mapping_generation = mapping_generation;
    constexpr uint64_t MAX_TABLE_BYTES = 4ULL << 20;
    constexpr uint64_t PAGE = 4096;
    bool trackable = true;
    const auto add_table = [&](GPUVAddr gpu_addr, uint64_t size) {
        if (size == 0) {
            return;
        }
        if (size > MAX_TABLE_BYTES) {
            trackable = false;
            return;
        }
        const GPUVAddr end = gpu_addr + size;
        for (GPUVAddr page = gpu_addr & ~(PAGE - 1); page < end && trackable; page += PAGE) {
            const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(page);
            if (!device_addr) {
                continue;
            }
            if (!runtime_table_ranges.empty() &&
                runtime_table_ranges.back().first + runtime_table_ranges.back().second ==
                    *device_addr) {
                runtime_table_ranges.back().second += PAGE;
            } else {
                runtime_table_ranges.emplace_back(*device_addr, PAGE);
            }
        }
    };
    add_table(tic_addr, static_cast<uint64_t>(tic_count) * sizeof(TICEntry));
    add_table(tsc_addr, static_cast<uint64_t>(tsc_count) * sizeof(TSCEntry));
    if (!trackable) {
        runtime_table_ranges.clear();
        return;
    }
    for (const std::pair<DAddr, size_t>& range : runtime_table_ranges) {
        device_memory.UpdatePagesCachedCount(range.first, range.second, 1);
        device_memory.RegisterFlushCacheRegion(range.first, range.second, CacheType::TextureCache);
    }
    runtime_tables_tracked = true;
}

template <class P>
void TextureCache<P>::UntrackRuntimeDescriptorTables() {
    if (runtime_tables_tracked) {
        for (const std::pair<DAddr, size_t>& range : runtime_table_ranges) {
            device_memory.UpdatePagesCachedCount(range.first, range.second, -1);
        }
    }
    runtime_table_ranges.clear();
    runtime_tables_tracked = false;
    ++runtime_table_epoch;
}

template <class P>
bool TextureCache<P>::OverlapsRuntimeDescriptorTables(DAddr addr, size_t size) const noexcept {
    for (const std::pair<DAddr, size_t>& range : runtime_table_ranges) {
        if (addr < range.first + range.second && range.first < addr + size) {
            return true;
        }
    }
    return false;
}

template <class P>
bool TextureCache<P>::OverlapsRuntimeDescriptorTablesGPU(GPUVAddr gpu_addr,
                                                         size_t size) const noexcept {
    if (!runtime_tables_tracked) {
        return false;
    }
    const auto overlaps = [&](GPUVAddr table_addr, uint64_t table_size) {
        return table_size != 0 && gpu_addr < table_addr + table_size &&
               table_addr < gpu_addr + size;
    };
    return overlaps(runtime_tracked_tic_addr,
                    static_cast<uint64_t>(runtime_tracked_tic_count) * sizeof(TICEntry)) ||
           overlaps(runtime_tracked_tsc_addr,
                    static_cast<uint64_t>(runtime_tracked_tsc_count) * sizeof(TSCEntry));
}

template <class P>
void TextureCache<P>::SynchronizeComputeDescriptors(const VideoCommon::IR::ComputeCommand& dispatch)
{
    const uint32_t tic_limit = dispatch.TextureTableLimit();
    const uint32_t tsc_limit = dispatch.SamplerTableLimit();
    const GPUVAddr tsc_gpu_addr = dispatch.sampler_table;
    if (channel_state->compute_sampler_table.Synchronize(tsc_gpu_addr, tsc_limit))
    {
        channel_state->compute_sampler_ids.resize(tsc_limit + 1, CORRUPT_ID);
    }
    if (channel_state->compute_image_table.Synchronize(dispatch.texture_table, tic_limit))
    {
        channel_state->compute_image_view_ids.resize(tic_limit + 1, CORRUPT_ID);
    }
}

template <class P>
bool TextureCache<P>::IsCompute3DImage(uint32_t index, bool is_integer, bool is_signed)
{
    DescriptorTable<TICEntry> & table = channel_state->compute_image_table;
    if (index > table.Limit())
    {
        return false;
    }
    const auto [tic, is_new] = table.Read(index);
    if (is_new)
    {
        channel_state->compute_image_view_ids[index] = CORRUPT_ID;
    }
    if (tic.texture_type != Tegra::Texture::TextureType::Texture3D ||
        tic.Address() == 0 || tic.Address() >= (1ULL << 40) ||
        !gpu_memory->GpuToCpuAddress(tic.Address()).has_value())
    {
        return false;
    }
    const PixelFormat format = PixelFormatFromTextureInfo(
        tic.format, tic.r_type, tic.g_type, tic.b_type, tic.a_type, tic.srgb_conversion);
    return VideoCore::Surface::IsPixelFormatInteger(format) == is_integer &&
           (tic.r_type == Tegra::Texture::ComponentType::SINT) == is_signed;
}

template <class P>
bool TextureCache<P>::RescaleRenderTargets(const VideoCommon::IR::ClearCommand * clear)
{
    VideoCommon::IR::DirtyState::Flags & flags = graphics->dirty.flags;
    uint32_t scale_rating = 0;
    bool rescaled = false;
    std::array<ImageId, NUM_RT> tmp_color_images{};
    ImageId tmp_depth_image{};
    do
    {
        flags[Dirty::RenderTargets] = false;

        has_deleted_images = false;
        // Render target control is used on all render targets, so force look ups when this one is
        // up
        const bool force = flags[Dirty::RenderTargetControl];
        flags[Dirty::RenderTargetControl] = false;

        scale_rating = 0;
        bool any_rescaled = false;
        bool can_rescale = true;
        const auto check_rescale = [&](ImageViewId view_id, ImageId & id_save) {
            if (view_id != NULL_IMAGE_VIEW_ID && view_id != ImageViewId{})
            {
                const ImageView & view = slot_image_views[view_id];
                const ImageId image_id = view.image_id;
                id_save = image_id;
                Image & image = slot_images[image_id];
                can_rescale &= ImageCanRescale(image);
                any_rescaled |= True(image.flags & ImageFlagBits::Rescaled) ||
                                GetFormatType(image.info.format) != SurfaceType::ColorTexture;
                scale_rating = std::max<uint32_t>(scale_rating, image.scale_tick <= frame_tick
                                                               ? image.scale_rating + 1U
                                                               : image.scale_rating);
            }
            else
            {
                id_save = CORRUPT_ID;
            }
        };
        for (size_t index = 0; index < NUM_RT; ++index)
        {
            ImageViewId & color_buffer_id = render_targets.color_buffer_ids[index];
            if (flags[Dirty::ColorBuffer0 + index] || force)
            {
                flags[Dirty::ColorBuffer0 + index] = false;
                BindRenderTarget(&color_buffer_id, FindColorBuffer(index, clear));
            }
            check_rescale(color_buffer_id, tmp_color_images[index]);
        }
        if (flags[Dirty::ZetaBuffer] || force)
        {
            flags[Dirty::ZetaBuffer] = false;
            BindRenderTarget(&render_targets.depth_buffer_id, FindDepthBuffer(clear));
        }
        check_rescale(render_targets.depth_buffer_id, tmp_depth_image);

        if (has_deleted_images)
        {
            // The images found before the deletion can be gone
            continue;
        }
        if (can_rescale)
        {
            rescaled = any_rescaled || scale_rating >= 2;
            const auto scale_up = [this](ImageId image_id) {
                if (image_id != CORRUPT_ID)
                {
                    Image & image = slot_images[image_id];
                    ScaleUp(image);
                }
            };
            if (rescaled)
            {
                for (size_t index = 0; index < NUM_RT; ++index)
                {
                    scale_up(tmp_color_images[index]);
                }
                scale_up(tmp_depth_image);
                scale_rating = 2;
            }
        }
        else
        {
            rescaled = false;
            const auto scale_down = [this](ImageId image_id) {
                if (image_id != CORRUPT_ID)
                {
                    Image & image = slot_images[image_id];
                    ScaleDown(image);
                }
            };
            for (size_t index = 0; index < NUM_RT; ++index)
            {
                scale_down(tmp_color_images[index]);
            }
            scale_down(tmp_depth_image);
            scale_rating = 1;
        }
    } while (has_deleted_images);
    const auto set_rating = [this, scale_rating](ImageId image_id) {
        if (image_id != CORRUPT_ID)
        {
            Image & image = slot_images[image_id];
            image.scale_rating = scale_rating;
            if (image.scale_tick <= frame_tick)
            {
                image.scale_tick = frame_tick + 1;
            }
        }
    };
    for (size_t index = 0; index < NUM_RT; ++index)
    {
        set_rating(tmp_color_images[index]);
    }
    set_rating(tmp_depth_image);

    return rescaled;
}

template <class P>
void TextureCache<P>::UpdateRenderTargets(bool is_clear, const VideoCommon::IR::ClearCommand * clear)
{
    using namespace VideoCommon::Dirty;
    VideoCommon::IR::DirtyState::Flags & flags = graphics->dirty.flags;
    // Aliases that never agree on a scale unbind a target on every pass
    static constexpr uint32_t MAX_PASSES = 2;
    uint32_t passes = 0;
    if (!flags[Dirty::RenderTargets])
    {
        PrepareRenderTargets(is_clear, clear);
        if (!flags[Dirty::RenderTargets])
        {
            return;
        }
        ++passes;
    }

    // Before the targets change: the outgoing ones' pass is over, which is where the
    // copies feeding their sampled aliases cost nothing extra.
    SyncEagerAliases();
    do
    {
        // Each pass looks the targets up again from the registers
        ++render_targets_generation;
        const bool rescaled = RescaleRenderTargets(is_clear ? clear : nullptr);
        if (is_rescaling != rescaled)
        {
            flags[Dirty::RescaleViewports] = true;
            flags[Dirty::RescaleScissors] = true;
            is_rescaling = rescaled;
        }
        PrepareRenderTargets(is_clear, clear);
        ++passes;
    } while (flags[Dirty::RenderTargets] && passes < MAX_PASSES);
    if (graphics_runtime_table.has_deferred_rt_aliases)
    {
        ++alias_dirty_epoch;
    }

    const VideoCommon::IR::TargetsBlock & block = *ir_draw->targets;
    render_targets.draw_buffers = block.output_slots;
    uint32_t up_scale = 1;
    uint32_t down_shift = 0;
    if (is_rescaling)
    {
        up_scale = videoSettings.resolution_info.up_scale;
        down_shift = videoSettings.resolution_info.down_shift;
    }
    render_targets.size = Extent2D{
        (block.render_width * up_scale) >> down_shift,
        (block.render_height * up_scale) >> down_shift,
    };
    render_targets.is_rescaled = is_rescaling;

    flags[Dirty::DepthBiasGlobal] = true;
}

template <class P>
void TextureCache<P>::PrepareRenderTargets(bool is_clear, const VideoCommon::IR::ClearCommand * clear)
{
    // References: preparing an image can delete a view and unbind it
    for (size_t index = 0; index < NUM_RT; ++index)
    {
        ImageViewId & color_buffer_id = render_targets.color_buffer_ids[index];
        PrepareImageView(color_buffer_id, true,
                         is_clear && IsFullClear(color_buffer_id, true, index, clear));
        MarkRenderTarget(color_buffer_id);
    }
    ImageViewId & depth_buffer_id = render_targets.depth_buffer_id;
    PrepareImageView(depth_buffer_id, true,
                     is_clear && IsFullClear(depth_buffer_id, false, 0, clear));
    MarkRenderTarget(depth_buffer_id);
    NoteRenderTargetsMarked();
}

template <class P>
void TextureCache<P>::MarkRenderTargetsModifiedSlow()
{
    const auto mark = [this](ImageViewId view_id) {
        if (!view_id)
        {
            return;
        }
        const ImageViewBase & view = slot_image_views[view_id];
        if (view.IsBuffer())
        {
            return;
        }
        Image & image = slot_images[view.image_id];
        MarkModification(image, view.image_id, &view.range,
                         ir_draw ? ir_draw->targets->WriteBoundsWidth() : 0);
        lru_cache.Touch(image.lru_index, frame_tick);
        MarkRenderTarget(view_id);
    };
    for (const ImageViewId color_buffer_id : render_targets.color_buffer_ids)
    {
        mark(color_buffer_id);
    }
    mark(render_targets.depth_buffer_id);
    NoteRenderTargetsMarked();
}

template <class P>
void TextureCache<P>::SyncEagerAliases()
{
    // A texture aliasing a render target is synced lazily, when a draw samples it. By then
    // another pass is usually open, and the copy ends it: a tiler stores and reloads every
    // attachment of that pass. Images known to be sampled after their alias was drawn are
    // synced when the alias stops being a target instead, without refreshing their LRU tick
    // and only while they remain actively used.
    static constexpr uint64_t EAGER_ALIAS_SYNC_IDLE_FRAMES = 16;
    const auto sync_aliases_of = [&](ImageViewId view_id) {
        if (!view_id)
        {
            return;
        }
        const ImageViewBase & view = slot_image_views[view_id];
        if (view.IsBuffer() || !view.image_id)
        {
            return;
        }
        const Image & image = slot_images[view.image_id];
        boost::container::small_vector<ImageId, 4> pending;
        for (const AliasedImage & aliased : image.aliased_images)
        {
            ImageBase & alias = slot_images[aliased.id];
            if (False(alias.flags & ImageFlagBits::EagerAliasSync))
            {
                continue;
            }
            if (alias.last_eager_use_frame == std::numeric_limits<uint64_t>::max() ||
                (frame_tick > alias.last_eager_use_frame &&
                 frame_tick - alias.last_eager_use_frame > EAGER_ALIAS_SYNC_IDLE_FRAMES))
            {
                alias.flags &= ~ImageFlagBits::EagerAliasSync;
                continue;
            }
            if (alias.modification_tick < image.modification_tick)
            {
                pending.push_back(aliased.id);
            }
        }
        for (const ImageId alias_id : pending)
        {
            // Sync directly without touching the LRU so stale aliases remain eligible for GC.
            Image & alias = slot_images[alias_id];
            RefreshContents(alias, alias_id);
            SynchronizeAliases(alias_id);
        }
    };
    const VideoCommon::IR::DirtyState::Flags & flags = graphics->dirty.flags;
    const bool force = flags[VideoCommon::Dirty::RenderTargetControl];
    for (size_t index = 0; index < NUM_RT; ++index)
    {
        if (force || flags[VideoCommon::Dirty::ColorBuffer0 + index])
        {
            sync_aliases_of(render_targets.color_buffer_ids[index]);
        }
    }
    if (force || flags[VideoCommon::Dirty::ZetaBuffer])
    {
        sync_aliases_of(render_targets.depth_buffer_id);
    }
}

template <class P>
void TextureCache<P>::MarkRenderTarget(ImageViewId view_id)
{
    if (!view_id)
    {
        return;
    }
    const ImageViewBase & view = slot_image_views[view_id];
    if (!view.IsBuffer())
    {
        Image & image = slot_images[view.image_id];
        if (image.last_render_frame != frame_tick)
        {
            if (image.last_render_frame > frame_tick)
            {
                has_new_render_targets = true;
                image.render_frame_bits = 1;
            }
            else
            {
                const uint64_t age = frame_tick - image.last_render_frame;
                image.render_frame_bits =
                    (age < 32 ? image.render_frame_bits << age : 0) | 1;
            }
            image.last_render_frame = frame_tick;
        }
    }
}

template <class P>
bool TextureCache<P>::RenderTargetsDrawnBefore() const
{
    const auto drawn_before = [this](ImageViewId view_id) {
        if (!view_id)
        {
            return true;
        }
        const ImageViewBase & view = slot_image_views[view_id];
        if (view.IsBuffer())
        {
            return true;
        }
        // Only a target the game draws again frame after frame gets the skipped draw back. A
        // target drawn now and then (an icon or another texture the game renders once and keeps,
        // even one reused for different contents) keeps whatever this draw leaves in it.
        const Image & image = slot_images[view.image_id];
        if (image.last_render_frame > frame_tick)
        {
            return false;
        }
        uint32_t bits = image.render_frame_bits;
        if (image.last_render_frame != frame_tick)
        {
            const uint64_t age = frame_tick - image.last_render_frame;
            bits = age < 32 ? bits << age : 0;
        }
        // The 16 frames before this one. Four draws, as when the window was 8 frames: a target
        // refreshed every few frames qualifies, one drawn on just two frames (a bake during a
        // load) does not and keeps its draws.
        constexpr uint32_t RecentFrames = 0x1FFFEU;
        constexpr int MinRecentDraws = 4;
        return std::popcount(bits & RecentFrames) >= MinRecentDraws;
    };
    return std::ranges::all_of(render_targets.color_buffer_ids, drawn_before) &&
           drawn_before(render_targets.depth_buffer_id);
}

template <class P>
typename P::Framebuffer * TextureCache<P>::GetFramebuffer()
{
    // Asked several times per draw with the same targets: skip hashing the key again.
    if (!last_framebuffer_id || !(last_framebuffer_key == render_targets))
    {
        last_framebuffer_id = GetFramebufferId(render_targets);
        last_framebuffer_key = render_targets;
        if (coherence_manager && coherence_manager->DependenciesEnabled()) [[unlikely]]
        {
            coherence_manager->Dependencies().NextPassId();
        }
    }
    return &slot_framebuffers[last_framebuffer_id];
}

template <class P>
typename P::Framebuffer * TextureCache<P>::GetClearFramebuffer(size_t color_attachment, uint32_t layer)
{
    const bool is_color = color_attachment < NUM_RT;
    const ImageViewId source_id = is_color ? render_targets.color_buffer_ids[color_attachment]
                                           : render_targets.depth_buffer_id;
    const ImageView & source = slot_image_views[source_id];
    ASSERT(layer < static_cast<uint32_t>(source.range.extent.layers));
    SubresourceRange range = source.range;
    range.base.layer += static_cast<int32_t>(layer);
    range.extent.layers = 1;
    const ImageId image_id = source.image_id;
    const ImageViewInfo view_info{ImageViewType::e2D, source.format, range};
    const ImageViewId view_id = FindOrEmplaceImageView(image_id, view_info);
    const RenderTargets key{
        .color_buffer_ids = {is_color ? view_id : ImageViewId{}},
        .depth_buffer_id = is_color ? ImageViewId{} : view_id,
        .size = render_targets.size,
        .is_rescaled = render_targets.is_rescaled,
    };
    return &slot_framebuffers[GetFramebufferId(key)];
}

template <class P>
template <bool has_blacklists, bool compute>
void TextureCache<P>::FillImageViews(DescriptorTable<TICEntry> & table,
                                     std::span<ImageViewId> cached_image_view_ids,
                                     std::span<ImageViewInOut> views)
{
    // Large bindless arrays repeat the same few handles. Within a pass, a later visit of an
    // index would read the same descriptor and find the same view, so it reuses the result.
    // Nothing is kept across passes: guest memory may change between them.
    const bool skip_repeats = views.size() >= 64;
    if (skip_repeats && visited_pass.size() <= table.Limit())
    {
        visited_pass.resize(size_t{table.Limit()} + 1, 0);
        visited_view_ids.resize(visited_pass.size());
    }
    bool has_blacklisted = false;
    do
    {
        has_deleted_images = false;
        if constexpr (has_blacklists)
        {
            has_blacklisted = false;
        }
        if (skip_repeats && ++current_visit_pass == 0)
        {
            std::ranges::fill(visited_pass, 0);
            current_visit_pass = 1;
        }
        for (ImageViewInOut & view : views)
        {
            if constexpr (compute)
            {
                if (view.depth_compare && view.index <= table.Limit())
                {
                    // Only an R32F reinterpretation needs a separate comparison view.
                    // Ordinary depth formats can reuse the TIC-indexed view.
                    const auto [tic, changed] = table.Read(view.index);
                    if (changed)
                    {
                        cached_image_view_ids[view.index] = CORRUPT_ID;
                        if (skip_repeats)
                        {
                            visited_pass[view.index] = 0;
                        }
                    }
                    if (FindPixelFormat(tic.format, tic.r_type, tic.g_type, tic.b_type, tic.a_type,
                                        tic.srgb_conversion != 0) != PixelFormat::R32_FLOAT)
                    {
                        if (skip_repeats && !has_deleted_images &&
                            visited_pass[view.index] == current_visit_pass)
                        {
                            view.id = visited_view_ids[view.index];
                            continue;
                        }
                        view.id = VisitImageView(table, cached_image_view_ids, view.index, &tic);
                        if (skip_repeats && !has_deleted_images)
                        {
                            visited_view_ids[view.index] = view.id;
                            visited_pass[view.index] = current_visit_pass;
                        }
                        continue;
                    }
                    TICEntry depth = tic;
                    depth.format.Assign(Tegra::Texture::TextureFormat::Z32);
                    view.id = FindImageView(depth);
                    if (view.id != NULL_IMAGE_VIEW_ID)
                    {
                        PrepareImageViewForSample(view.id);
                    }
                    continue;
                }
            }
            // A deletion or rescale erases views mid-pass, so the stored results may be gone.
            // The pass is repeated anyway; visit the rest of it without reusing them.
            if (skip_repeats && !has_deleted_images && view.index <= table.Limit())
            {
                uint32_t & pass = visited_pass[view.index];
                ImageViewId & visited_id = visited_view_ids[view.index];
                if (pass != current_visit_pass)
                {
                    pass = current_visit_pass;
                    visited_id = VisitImageView(table, cached_image_view_ids, view.index);
                }
                view.id = visited_id;
            }
            else
            {
                view.id = VisitImageView(table, cached_image_view_ids, view.index);
            }
            if constexpr (has_blacklists && requires { runtime.LimitsViewFormats(); })
            {
                const ImageView & image_view = slot_image_views[view.id];
                if (view.storage_format && runtime.LimitsViewFormats() &&
                    image_view.image_id != NULL_IMAGE_ID &&
                    !runtime.CanView(slot_images[image_view.image_id].info,
                                     image_view.StorageFormat(*view.storage_format)))
                {
                    AllowAllViewFormats(image_view.image_id);
                }
            }
            if constexpr (has_blacklists)
            {
                if (view.blacklist && view.id != NULL_IMAGE_VIEW_ID)
                {
                    const ImageViewBase & image_view{slot_image_views[view.id]};
                    Image & image = slot_images[image_view.image_id];
                    if (True(image.flags & ImageFlagBits::MergedRows)) [[unlikely]]
                    {
                        // Stores count guest rows, which the host image no longer has, and nothing
                        // could write them back: the null view drops them
                        if (!std::exchange(reported_merged_store, true))
                        {
                            LOG_ERROR(HW_GPU, "Dropping the stores to an image of {}x{}, taller than the host allows",
                                      image.info.size.width, image.info.size.height);
                        }
                        view.id = NULL_IMAGE_VIEW_ID;
                        continue;
                    }
                    has_blacklisted |= ScaleDown(image);
                    image.scale_rating = 0;
                }
            }
        }
    } while (has_deleted_images || (has_blacklists && has_blacklisted));
}

template <class P>
ImageViewId TextureCache<P>::VisitImageView(DescriptorTable<TICEntry> & table,
                                            std::span<ImageViewId> cached_image_view_ids,
                                            uint32_t index, const TICEntry* snapshot,
                                            bool revalidate_null)
{
    if (index > table.Limit())
    {
        LOG_TRACE(HW_GPU, "Invalid image view index={}", index);
        return NULL_IMAGE_VIEW_ID;
    }
    ImageViewId & image_view_id = cached_image_view_ids[index];
    const bool fast_graphics = !snapshot && !revalidate_null &&
                               &table == &channel_state->graphics_image_table &&
                               CanUseGraphicsDescriptorCache();
    if (fast_graphics && table.IsClean(index) && image_view_id != CORRUPT_ID &&
        image_view_id != NULL_IMAGE_VIEW_ID) [[likely]]
    {
        return PrepareVisitedImageView(image_view_id);
    }
    const auto [descriptor, is_new] =
        snapshot ? std::pair{*snapshot, table.UpdateCachedDescriptor(index, *snapshot)}
                 : table.Read(index);
    if (is_new || image_view_id == CORRUPT_ID ||
        (revalidate_null && image_view_id == NULL_IMAGE_VIEW_ID))
    {
        image_view_id = FindImageView(descriptor);
    }
    if (fast_graphics && CanUseGraphicsDescriptorCache() && image_view_id != CORRUPT_ID &&
        image_view_id != NULL_IMAGE_VIEW_ID)
    {
        table.MarkClean(index);
    }
    if (image_view_id == NULL_IMAGE_VIEW_ID)
    {
        return NULL_IMAGE_VIEW_ID;
    }
    return PrepareVisitedImageView(image_view_id);
}

template <class P>
ImageViewId TextureCache<P>::PrepareVisitedImageView(ImageViewId image_view_id)
{
    const uint64_t visited_epoch = image_view_epoch;
    PrepareImageViewForSample(image_view_id);
    const bool visited_view_deleted = visited_epoch != image_view_epoch;
    return visited_view_deleted ? NULL_IMAGE_VIEW_ID : image_view_id;
}

template <class P>
FramebufferId TextureCache<P>::GetFramebufferId(const RenderTargets & key)
{
    const auto [pair, is_new] = framebuffers.try_emplace(key);
    FramebufferId & framebuffer_id = pair->second;
    if (!is_new)
    {
        return framebuffer_id;
    }
    std::array<ImageView *, NUM_RT> color_buffers;
    std::ranges::transform(key.color_buffer_ids, color_buffers.begin(),
                           [this](ImageViewId id) { return id ? &slot_image_views[id] : nullptr; });
    ImageView * const depth_buffer =
        key.depth_buffer_id ? &slot_image_views[key.depth_buffer_id] : nullptr;
    framebuffer_id = slot_framebuffers.insert(runtime, color_buffers, depth_buffer, key);
    const auto link_view = [&](ImageViewId view_id) {
        if (!view_id)
        {
            return;
        }
        boost::container::small_vector<RenderTargets, 4> & list = view_framebuffers[view_id];
        if (std::ranges::find(list, key) == list.end())
        {
            list.push_back(key);
        }
    };
    link_view(key.depth_buffer_id);
    for (const ImageViewId color_id : key.color_buffer_ids)
    {
        link_view(color_id);
    }
    return framebuffer_id;
}

template <class P>
void TextureCache<P>::WriteMemory(DAddr cpu_addr, size_t size, bool keep_tracked)
{
    if (OverlapsDescriptorTables(cpu_addr, size))
    {
        UntrackGraphicsDescriptorTables();
    }
    if (OverlapsRuntimeDescriptorTables(cpu_addr, size))
    {
        UntrackRuntimeDescriptorTables();
    }
    ForEachImageInRegion(cpu_addr, size, [this, cpu_addr, size, keep_tracked](ImageId image_id, Image & image) {
        if (keep_tracked && False(image.flags & ImageFlagBits::Sparse)) {
            const DAddr begin = std::max<DAddr>(cpu_addr, image.cpu_addr);
            const DAddr end = std::min<DAddr>(cpu_addr + size, image.cpu_addr_end);
            if (begin < end) {
                image.dirty_spans.Add(static_cast<uint32_t>(begin - image.cpu_addr),
                                      static_cast<uint32_t>(end - image.cpu_addr));
            }
        } else if (keep_tracked && CanUploadSparsePages(image)) {
            for (const ImageMapId map_id : sparse_views.find(image_id)->second) {
                const ImageMapView& map = slot_map_views[map_id];
                const DAddr begin = std::max<DAddr>(cpu_addr, map.cpu_addr);
                const DAddr end = std::min<DAddr>(cpu_addr + size, map.cpu_addr + map.size);
                if (begin < end) {
                    const GPUVAddr offset = map.gpu_addr - image.gpu_addr - map.cpu_addr;
                    image.dirty_spans.Add(static_cast<uint32_t>(begin + offset),
                                          static_cast<uint32_t>(end + offset));
                }
            }
        } else {
            image.dirty_spans.MarkFull();
        }
        MarkImageCpuModified(image_id, image, keep_tracked);
    });
}

template <class P>
void TextureCache<P>::MarkImageCpuModified(ImageId image_id, Image& image, bool keep_tracked)
{
    if (False(image.flags & ImageFlagBits::CpuModified))
    {
        image.flags |= ImageFlagBits::CpuModified;
        view_content_signal.Raise();
        LogCpuModifiedImage(image_id);
        if (ReadsBackForCpu() && !image.info.forced_flushed)
        {
            // A copy of what the GPU drew earlier must not replace what the CPU wrote.
            CancelPendingDownloads(image_id);
        }
    }
    if (!keep_tracked && True(image.flags & ImageFlagBits::Tracked))
    {
        UntrackImage(image, image_id);
    }
    else if (True(image.flags & ImageFlagBits::NativeReadTracked))
    {
        UpdateNativeReadTracking(image, image_id);
    }
}

template <class P>
template <typename BufferHandle>
void TextureCache<P>::UpdateImagesFromBuffer(DAddr cpu_addr, size_t size, BufferHandle buffer,
                                             uint64_t buffer_offset)
{
    view_content_signal.Raise();
    if constexpr (requires(Image & image) { image.UploadSwizzledFromBuffer(buffer, buffer_offset); })
    {
        // A GPU compute dispatch can write the bytes of a block-linear image through an SSBO.
        // Do not infer that a partially overlapping buffer contains the entire image.
        constexpr size_t MAX_BINDING_PADDING = 64 * 1024;
        ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image & image) {
            if (image.cpu_addr != cpu_addr || image.guest_size_bytes > size ||
                size - image.guest_size_bytes > MAX_BINDING_PADDING ||
                True(image.flags & ImageFlagBits::Remapped) ||
                True(image.flags & ImageFlagBits::Sparse) ||
                !image.UploadSwizzledFromBuffer(buffer, buffer_offset))
            {
                return;
            }
            if (True(image.flags & ImageFlagBits::CpuModified))
            {
                image.flags &= ~ImageFlagBits::CpuModified;
                if (False(image.flags & ImageFlagBits::Tracked))
                {
                    TrackImage(image, id);
                }
                ClearDirtySpans(image);
            }
            MarkModification(image, id);
        });
    }
}

template <class P>
void TextureCache<P>::DownloadMemory(DAddr cpu_addr, size_t size, bool native_read)
{
    static const bool release_native = std::getenv("NXEMU_NCE_RELEASE_READBACK") != nullptr;
    boost::container::small_vector<ImageId, 16> images;
    ForEachImageInRegion(cpu_addr, size, [this, &images, native_read](ImageId image_id, ImageBase & image) {
        if (!image.IsSafeDownload())
        {
            return;
        }
        // The release candidate uses ordinary download ownership: the backing is
        // current after publication, and MarkModification protects it on the next
        // GPU write. Keeping GpuModified here recopies unchanged images on later faults.
        if (!native_read || release_native)
        {
            image.flags &= ~ImageFlagBits::GpuModified;
            ++gpu_modified_clears;
        }
        images.push_back(image_id);
    });
    if (images.empty())
    {
        return;
    }
    if (coherence_manager && coherence_manager->DependenciesEnabled()) [[unlikely]]
    {
        Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
        const ResourceLifetimeManager * const life = sentenced_images.Manager();
        const uint64_t tick = life ? life->CaptureCurrentPoint().Get(QueueId::Graphics) : 0;
        const uint64_t map_gen = coherence_manager->MappingGeneration();
        Coherence::ScopedDependencyCommand cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::CpuReadback,
                       .tick = tick,
                       .mapping_gen = map_gen,
                   });
        for (const ImageId id : images)
        {
            const ImageBase & img = slot_images[id];
            RecordImageAccess(
                deps, gpu_memory, device_memory, img, Coherence::AccessIntent::Read,
                Coherence::AccessStage::Host,
                Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                       .id = img.resource_uid.Get(),
                                       .version = img.modification_tick,
                                       .mapping_gen = map_gen});
        }
    }
    std::ranges::sort(images, [this](ImageId lhs, ImageId rhs) {
        return slot_images[lhs].modification_tick < slot_images[rhs].modification_tick;
    });
    // Keep independent staging allocations alive until their shared GPU fence completes.
    // Waiting once per image serializes CPU and GPU when a readback spans multiple images.
    static const bool batch_native = std::getenv("NXEMU_NCE_BATCH_READBACK") != nullptr;
    static const bool serial = std::getenv("NXEMU_SERIAL_TEXTURE_READBACK") != nullptr;
    if (!serial && (images.size() > 1 || (native_read && batch_native)))
    {
        constexpr size_t MAX_BATCH_BYTES = 64_MiB;
        constexpr size_t MAX_BATCH_IMAGES = 64;
        boost::container::small_vector<std::pair<ImageId, AsyncBuffer>, 4> downloads;
        size_t batch_bytes{};
        const auto finish = [&] {
            if (downloads.empty()) return;
            runtime.Finish();
            for (auto & [id, map] : downloads)
            {
                Image & image = slot_images[id];
                // Without its address space the image stays unpublished: a later read downloads it again
                Tegra::MemoryManager * const image_memory = ImageGpuMemory(image);
                if (image_memory == nullptr)
                {
                    runtime.FreeDeferredStagingBuffer(map);
                    continue;
                }
                WriteBackImage(*image_memory, image, FullDownloadCopies(image.info), map.mapped_span);
                image.published_tick = image.modification_tick;
                image.published_observed_pages = false;
                MarkReadbackSynchronized(image);
                UpdateNativeReadTracking(image, id);
                RefreshUnpublishedRead(image.cpu_addr, image.guest_size_bytes);
                runtime.FreeDeferredStagingBuffer(map);
            }
            downloads.clear();
            batch_bytes = 0;
        };
        for (const ImageId id : images)
        {
            Image & image = slot_images[id];
            if (!downloads.empty() &&
                (downloads.size() >= MAX_BATCH_IMAGES || batch_bytes >= MAX_BATCH_BYTES ||
                 image.unswizzled_size_bytes > MAX_BATCH_BYTES - batch_bytes))
            {
                finish();
            }
            std::pair<ImageId, AsyncBuffer> & download = downloads.emplace_back(
                id, runtime.DownloadStagingBuffer(image.unswizzled_size_bytes, true));
            image.DownloadMemory(download.second, FullDownloadCopies(image.info));
            batch_bytes += image.unswizzled_size_bytes;
        }
        finish();
        return;
    }
    for (const ImageId image_id : images)
    {
        Image & image = slot_images[image_id];
        AsyncBuffer map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
        const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
        image.DownloadMemory(map, copies);
        runtime.Finish();
        // Without its address space the image stays unpublished: a later read downloads it again
        Tegra::MemoryManager * const image_memory = ImageGpuMemory(image);
        if (image_memory == nullptr)
        {
            continue;
        }
        WriteBackImage(*image_memory, image, copies, map.mapped_span);
        image.published_tick = image.modification_tick;
        image.published_observed_pages = false;
        MarkReadbackSynchronized(image);
        UpdateNativeReadTracking(image, image_id);
        RefreshUnpublishedRead(image.cpu_addr, image.guest_size_bytes);
    }
}

template <class P>
std::optional<RasterizerDownloadArea> TextureCache<P>::GetFlushArea(DAddr cpu_addr,
                                                                    uint64_t size)
{
    constexpr bool observed = OBSERVED_READBACK;
    if (observed && size != 0)
    {
        const DAddr end = Common::AlignUp(cpu_addr + size, ReadbackPageTracker::PAGE_SIZE);
        cpu_addr = Common::AlignDown(cpu_addr, ReadbackPageTracker::PAGE_SIZE);
        size = end - cpu_addr;
    }
    std::optional<RasterizerDownloadArea> area{};
    ForEachImageInRegion(cpu_addr, size, [&](ImageId image_id, ImageBase & image) {
        if (True(image.flags & ImageFlagBits::CpuModified))
        {
            // Guest memory is newer than an image kept tracked by WriteMemory: let the CPU read it
            if (True(image.flags & ImageFlagBits::Tracked))
            {
                UntrackImage(image, image_id);
            }
            return;
        }
        if (False(image.flags & ImageFlagBits::GpuModified))
        {
            return;
        }
        if (!area)
        {
            area.emplace();
            area->startAddress = cpu_addr;
            area->endAddress = cpu_addr + size;
            area->preemtive = true;
        }
        if (False(image.flags & ImageFlagBits::Sparse))
        {
            area->startAddress = std::min(area->startAddress, image.cpu_addr);
            area->endAddress = std::max(area->endAddress, image.cpu_addr_end);
        }
        else if (const SparseViews::const_iterator it = sparse_views.find(image_id); it != sparse_views.end())
        {
            // Unrelated memory can separate the parts of the image: only cover the requested ones
            for (const ImageMapId map_id : it->second)
            {
                const ImageMapView & map = slot_map_views[map_id];
                if (map.Overlaps(cpu_addr, size))
                {
                    area->startAddress = std::min(area->startAddress, map.cpu_addr);
                    area->endAddress = std::max(area->endAddress, map.cpu_addr + map.size);
                }
            }
        }
        for (ImageViewId image_view_id : image.image_view_ids)
        {
            ImageView & image_view = slot_image_views[image_view_id];
            image_view.flags |= ImageViewFlagBits::PreemtiveDownload;
        }
        area->preemtive &= image.info.forced_flushed;
        image.info.forced_flushed = true;
        MarkUnpublishedRead(image);
    });
    if (observed && area)
    {
        // Cache only the requested range in the OS, so the first read of another
        // page cannot inherit this image's preemptive-ready flag.
        area->preemtive &= readback_pages.Observe(cpu_addr, size);
        area->startAddress = cpu_addr;
        area->endAddress = cpu_addr + size;
    }
    return area;
}

template <class P>
bool TextureCache<P>::ReleasePublishedImages(DAddr cpu_addr, uint64_t size)
{
    bool all_published = true;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId image_id, ImageBase & image) {
        if (!image.IsSafeDownload())
        {
            return;
        }
        if (image.published_tick < image.modification_tick || image.published_observed_pages)
        {
            all_published = false;
            return;
        }
        image.flags &= ~ImageFlagBits::GpuModified;
        ++gpu_modified_clears;
        UpdateNativeReadTracking(image, image_id);
    });
    return all_published;
}

template <class P>
void TextureCache<P>::UnmapMemory(DAddr cpu_addr, size_t size)
{
    if (OverlapsDescriptorTables(cpu_addr, size))
    {
        UntrackGraphicsDescriptorTables();
    }
    if (OverlapsRuntimeDescriptorTables(cpu_addr, size))
    {
        UntrackRuntimeDescriptorTables();
    }
    view_binding_signal.Raise();
    readback_pages.Forget(cpu_addr, size);
    boost::container::small_vector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image &) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images)
    {
        Image & image = slot_images[id];
        if (True(image.flags & ImageFlagBits::Tracked))
        {
            UntrackImage(image, id);
        }
        UnregisterImage(id);
        DeleteImage(id);
    }
}

template <class P>
void TextureCache<P>::UnmapGPUMemory(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                     bool preserve_contents)
{
    // Mapping changes happen anywhere in the address space, only the tables' own ones move them
    if (OverlapsDescriptorTablesGPU(gpu_addr, size))
    {
        UntrackGraphicsDescriptorTables();
    }
    if (OverlapsRuntimeDescriptorTablesGPU(gpu_addr, size))
    {
        UntrackRuntimeDescriptorTables();
    }
    view_binding_signal.Raise();
    boost::container::small_vector<ImageId, 16> deleted_images;
    ForEachImageInRegionGPU(as_id, gpu_addr, size, [&](ImageId id, Image & image) {
        const bool covers_image = gpu_addr <= image.gpu_addr &&
                                  image.gpu_addr + image.guest_size_bytes <= gpu_addr + size;
        if (!preserve_contents && !covers_image && CanKeepSparseImage(image))
        {
            sparse_changes.push_back({id, as_id, gpu_addr, size});
            return;
        }
        deleted_images.push_back(id);
    });
    boost::container::small_vector<ImageViewId, 16> remapped_views;
    // Write older aliases first so the most recently modified image wins in guest memory.
    std::ranges::sort(deleted_images, [this](ImageId lhs, ImageId rhs) {
        return slot_images[lhs].modification_tick < slot_images[rhs].modification_tick;
    });
    constexpr size_t MAX_DOWNLOAD_BATCH_SIZE = 64_MiB;
    constexpr size_t MAX_DOWNLOAD_BATCH_IMAGES = 16;
    boost::container::small_vector<std::pair<ImageId, AsyncBuffer>, 4> downloads;
    size_t batch_size{};
    const auto finish_downloads = [&] {
        if (downloads.empty())
        {
            return;
        }
        runtime.Finish();
        for (auto & [id, map] : downloads)
        {
            const Image & image = slot_images[id];
            const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
            WriteBackImage(*this->GetFromID(as_id), image, copies, map.mapped_span);
            runtime.FreeDeferredStagingBuffer(map);
        }
        downloads.clear();
        batch_size = 0;
    };
    for (const ImageId id : deleted_images)
    {
        Image & image = slot_images[id];
        const bool fully_remapped =
            gpu_addr <= image.gpu_addr && image.gpu_addr - gpu_addr <= size &&
            image.guest_size_bytes <= size - (image.gpu_addr - gpu_addr);
        if ((preserve_contents || !fully_remapped) && image.IsSafeDownload())
        {
            if (!downloads.empty() &&
                (downloads.size() >= MAX_DOWNLOAD_BATCH_IMAGES ||
                 batch_size >= MAX_DOWNLOAD_BATCH_SIZE ||
                 image.unswizzled_size_bytes > MAX_DOWNLOAD_BATCH_SIZE - batch_size))
            {
                finish_downloads();
            }
            // Reserve buffers until their CPU readback is complete; share one GPU wait per batch.
            std::pair<ImageId, AsyncBuffer> & download = downloads.emplace_back(
                id, runtime.DownloadStagingBuffer(image.unswizzled_size_bytes, true));
            const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
            image.DownloadMemory(download.second, copies);
            batch_size += image.unswizzled_size_bytes;
        }
    }
    finish_downloads();
    for (const ImageId id : deleted_images)
    {
        MarkImageRemapped(id, slot_images[id], remapped_views);
    }
    ForgetRemappedViews(remapped_views);
}

template <class P>
void TextureCache<P>::MarkImageRemapped(
    ImageId image_id, Image & image,
    boost::container::small_vector<ImageViewId, 16> & remapped_views)
{
    image.flags &= ~ImageFlagBits::GpuModified;
    ++gpu_modified_clears;
    UpdateNativeReadTracking(image, image_id);
    if (False(image.flags & ImageFlagBits::CpuModified))
    {
        image.flags |= ImageFlagBits::CpuModified;
        LogCpuModifiedImage(image_id);
    }
    if (True(image.flags & ImageFlagBits::Tracked))
    {
        UntrackImage(image, image_id);
    }
    if (True(image.flags & ImageFlagBits::Remapped))
    {
        return;
    }
    image.flags |= ImageFlagBits::Remapped;
    remapped_views.insert(remapped_views.end(), image.image_view_ids.begin(),
                          image.image_view_ids.end());
}

template <class P>
void TextureCache<P>::ForgetRemappedViews(std::span<const ImageViewId> remapped_views)
{
    if (remapped_views.empty())
    {
        return;
    }
    // Remapping changes the backing memory even when the TIC descriptor bytes are unchanged.
    // Drop the cached TIC -> view entries of remapped images, then force the next binding
    // to read the descriptors again so it finds a view against the new mapping.
    RemoveImageViewReferences(remapped_views);
    for (size_t c : active_channel_ids)
    {
        TextureCacheChannelInfo & channel_info = channel_storage[c];
        channel_info.graphics_image_table.Invalidate();
        channel_info.compute_image_table.Invalidate();
    }
}

template <class P>
bool TextureCache<P>::CanUploadSparsePages(const Image & image) const
{
    // A small image is quick to upload whole
    constexpr uint64_t min_size = 4_MiB;
    constexpr ImageFlagBits excluded = ImageFlagBits::AcceleratedUpload | ImageFlagBits::Converted |
                                       ImageFlagBits::Rescaled | ImageFlagBits::MergedRows |
                                       ImageFlagBits::AsynchronousDecode;
    return True(image.flags & ImageFlagBits::Sparse) && False(image.flags & excluded) &&
           image.guest_size_bytes >= min_size &&
           VideoCore::Surface::GetFormatType(image.info.format) ==
               VideoCore::Surface::SurfaceType::ColorTexture &&
           PlanUnswizzleImageRows(image.gpu_addr, image.info, 0, 1).layout_valid;
}

template <class P>
bool TextureCache<P>::CanKeepSparseImage(const Image & image) const
{
    constexpr ImageFlagBits excluded = ImageFlagBits::Remapped | ImageFlagBits::GpuModified |
                                       ImageFlagBits::DownloadQueued | ImageFlagBits::Alias;
    return True(image.flags & ImageFlagBits::Registered) && False(image.flags & excluded) &&
           image.aliased_images.empty() && CanUploadSparsePages(image);
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachMappedRange(Tegra::MemoryManager & memory, GPUVAddr gpu_addr,
                                         DAddr cpu_addr, size_t size, Func && func) const
{
    if (!memory.IsContinuousRange(gpu_addr, size))
    {
        const boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> ranges =
            memory.GetSubmappedDeviceRange(gpu_addr, size);
        for (const auto & [addr, range_size] : ranges)
        {
            func(addr, range_size);
        }
        if (!ranges.empty())
        {
            return;
        }
    }
    func(cpu_addr, size);
}

template <class P>
bool TextureCache<P>::UpdateSparseOverlaps(ImageId image_id, Image & image,
                                           Tegra::MemoryManager & memory)
{
    const bool broken_views = runtime.HasBrokenTextureViewFormats();
    const bool native_bgr = runtime.HasNativeBgr();
    boost::container::small_vector<ImageId, 16> overlaps;
    bool shares_contents = false;
    ForEachMappedRange(memory, image.gpu_addr, image.cpu_addr, image.guest_size_bytes,
                       [&](DAddr addr, size_t size) {
        ForEachImageInRegion(addr, size, [&](ImageId other_id, Image & other) {
            if (other_id == image_id || other.info.type == ImageType::Linear ||
                std::ranges::find(overlaps, other_id) != overlaps.end())
            {
                return;
            }
            overlaps.push_back(other_id);
            if (True(other.flags & ImageFlagBits::Remapped) ||
                std::ranges::find(image.overlapping_images, other_id) !=
                    image.overlapping_images.end())
            {
                return;
            }
            constexpr RelaxedOptions options = RelaxedOptions::Size | RelaxedOptions::Format;
            shares_contents |=
                ResolveOverlap(image.info, image.gpu_addr, image.cpu_addr, other, true,
                               broken_views, native_bgr).has_value() ||
                IsSubresource(image.info, other, image.gpu_addr, options, broken_views, native_bgr) ||
                IsSubresource(other.info, image, other.gpu_addr, options, broken_views, native_bgr);
        });
    });
    if (shares_contents)
    {
        return false;
    }
    const std::vector<ImageId> old_overlaps = image.overlapping_images;
    for (const ImageId other_id : old_overlaps)
    {
        if (std::ranges::find(overlaps, other_id) == overlaps.end())
        {
            UnlinkOverlap(image_id, other_id);
        }
    }
    for (const ImageId other_id : overlaps)
    {
        if (False(slot_images[other_id].flags & ImageFlagBits::Remapped) &&
            std::ranges::find(old_overlaps, other_id) == old_overlaps.end())
        {
            LinkOverlap(image_id, other_id);
        }
    }
    return true;
}

template <class P>
void TextureCache<P>::LinkOverlap(ImageId lhs_id, ImageId rhs_id)
{
    const auto link = [this](ImageId image_id, ImageId other_id) {
        ImageBase & image = slot_images[image_id];
        image.overlapping_images.push_back(other_id);
        image.msaa_overlap_count += slot_images[other_id].info.num_samples != 1 ? 1 : 0;
        if (image.info.resources.levels == 1 && image.info.block.depth == 0 &&
            image.overlapping_images.size() > 1)
        {
            image.flags |= ImageFlagBits::BadOverlap;
        }
    };
    link(rhs_id, lhs_id);
    link(lhs_id, rhs_id);
    if (slot_images[lhs_id].info.num_samples != 1 || slot_images[rhs_id].info.num_samples != 1)
    {
        ++msaa_overlap_epoch;
    }
}

template <class P>
void TextureCache<P>::UnlinkOverlap(ImageId lhs_id, ImageId rhs_id)
{
    const auto unlink = [this](ImageId image_id, ImageId other_id) {
        ImageBase & image = slot_images[image_id];
        [[maybe_unused]] const size_t num_removed = std::erase(image.overlapping_images, other_id);
        ASSERT_MSG(num_removed == 1, "Invalid number of removed overlaps: {}", num_removed);
        if (slot_images[other_id].info.num_samples != 1)
        {
            --image.msaa_overlap_count;
        }
        image.CheckBadOverlapState();
    };
    unlink(rhs_id, lhs_id);
    unlink(lhs_id, rhs_id);
}

template <class P>
void TextureCache<P>::UpdateSparseImages()
{
    if (sparse_changes.empty())
    {
        return;
    }
    const std::vector<SparseChange> changes = std::exchange(sparse_changes, {});
    boost::container::small_vector<ImageId, 16> image_ids;
    for (const SparseChange & change : changes)
    {
        if (std::ranges::find(image_ids, change.image_id) == image_ids.end())
        {
            image_ids.push_back(change.image_id);
        }
    }
    boost::container::small_vector<ImageViewId, 16> remapped_views;
    for (const ImageId image_id : image_ids)
    {
        Image & image = slot_images[image_id];
        if (True(image.flags & ImageFlagBits::Remapped))
        {
            continue;
        }
        Tegra::MemoryManager * memory{};
        DirtySpanTracker dirty_spans = image.dirty_spans;
        for (const SparseChange & change : changes)
        {
            if (change.image_id != image_id)
            {
                continue;
            }
            memory = this->GetFromID(change.as_id);
            const GPUVAddr begin = std::max(change.gpu_addr, image.gpu_addr);
            const GPUVAddr end = std::min(change.gpu_addr + change.size,
                                          image.gpu_addr + image.guest_size_bytes);
            dirty_spans.Add(static_cast<uint32_t>(begin - image.gpu_addr),
                            static_cast<uint32_t>(end - image.gpu_addr));
        }
        std::optional<DAddr> first_addr = memory->GpuToCpuAddress(image.gpu_addr);
        if (!first_addr)
        {
            first_addr = memory->GpuToCpuAddress(image.gpu_addr, image.guest_size_bytes);
        }
        if (first_addr)
        {
            image.cpu_addr = *first_addr;
            image.cpu_addr_end = image.cpu_addr + image.guest_size_bytes;
        }
        if (!first_addr || !UpdateSparseOverlaps(image_id, image, *memory))
        {
            // Without memory or to join with another image: look for it again
            MarkImageRemapped(image_id, image, remapped_views);
            continue;
        }
        // Protected reads are counted apart, and dropped with the rest of the tracking
        if (True(image.flags & ImageFlagBits::NativeReadTracked)) [[unlikely]]
        {
            UntrackImage(image, image_id);
            RemoveSparseMaps(image_id);
            InsertSparseMaps(image_id, image, *memory);
            TrackImage(image, image_id);
        }
        else
        {
            const std::vector<std::pair<DAddr, uint64_t>> old_ranges = SparseMapRanges(image_id);
            RemoveSparseMaps(image_id);
            InsertSparseMaps(image_id, image, *memory);
            if (True(image.flags & ImageFlagBits::Tracked))
            {
                // The CPU can write to the image meanwhile: the pages it keeps stay protected
                for (const TrackedPageChange & change :
                     TrackedPageChanges(old_ranges, SparseMapRanges(image_id), Core::DEVICE_PAGESIZE))
                {
                    device_memory.UpdatePagesCachedCount(change.address, change.size, change.delta);
                }
                image.dirty_spans = dirty_spans;
            }
        }
        ++image_structure_epoch;
        MarkImageCpuModified(image_id, image, true);
    }
    ForgetRemappedViews(remapped_views);
}

template <class P>
bool TextureCache<P>::BlitImage(const VideoCommon::IR::BlitSurface & dst,
                                const VideoCommon::IR::BlitSurface & src,
                                const VideoCommon::IR::BlitConfig & copy)
{
    const std::optional<BlitImages> result = GetBlitImages(dst, src, copy);
    if (!result)
    {
        return false;
    }
    const BlitImages images = *result;
    const ImageId dst_id = images.dst_id;
    const ImageId src_id = images.src_id;

    if (runtime.IsReadBarrierPending())
    {
        runtime.BarrierFeedbackLoop();
    }
    PrepareImage(src_id, false, false);
    PrepareImage(dst_id, true, false);

    Image & dst_image = slot_images[dst_id];
    Image & src_image = slot_images[src_id];
    const std::optional src_base = src_image.TryFindBase(src.address);
    const std::optional dst_base = dst_image.TryFindBase(dst.address);
    if (coherence_manager && coherence_manager->DependenciesEnabled() && src_base && dst_base) [[unlikely]]
    {
        Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
        const ResourceLifetimeManager * const life = sentenced_images.Manager();
        const uint64_t tick = life ? life->CaptureCurrentPoint().Get(QueueId::Graphics) : 0;
        const uint64_t map_gen = coherence_manager->MappingGeneration();
        Coherence::ScopedDependencyCommand cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::Blit,
                       .tick = tick,
                       .mapping_gen = map_gen,
                   });
        const Coherence::ImageSubresource src_sub =
            MakeDependencySubresource(src_image, src_base->level, 1, src_base->layer, 1);
        const Coherence::ImageSubresource dst_sub =
            MakeDependencySubresource(dst_image, dst_base->level, 1, dst_base->layer, 1);
        RecordImageAccess(
            deps, gpu_memory, device_memory, src_image,
            Coherence::AccessIntent::Read, Coherence::AccessStage::Transfer,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                   .id = src_image.resource_uid.Get(),
                                   .version = src_image.modification_tick,
                                   .mapping_gen = map_gen},
            src_sub);
        RecordImageAccess(
            deps, gpu_memory, device_memory, dst_image,
            Coherence::AccessIntent::ReadWrite, Coherence::AccessStage::Transfer,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                   .id = dst_image.resource_uid.Get(),
                                   .version = dst_image.modification_tick,
                                   .mapping_gen = map_gen},
            dst_sub, Coherence::WriteCertainty::PossiblePartial);
    }
    // Before any view is made: scaling an image down erases its views, and src may be dst
    KeepNativeIfLevelIsMissing(src_id, src_base.value().level);
    KeepNativeIfLevelIsMissing(dst_id, dst_base.value().level);
    bool is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
    bool is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);

    const bool is_resolve = src_image.info.num_samples != 1 && dst_image.info.num_samples == 1;
    if (is_src_rescaled != is_dst_rescaled)
    {
        if (ImageCanRescale(src_image))
        {
            ScaleUp(src_image);
            is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
            if (is_resolve)
            {
                dst_image.info.rescaleable = true;
                for (const AliasedImage & alias : dst_image.aliased_images)
                {
                    Image & other_image = slot_images[alias.id];
                    other_image.info.rescaleable = true;
                }
            }
        }
        if (ImageCanRescale(dst_image))
        {
            ScaleUp(dst_image);
            is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);
        }
    }
    if (is_resolve && (is_src_rescaled != is_dst_rescaled))
    {
        // A resolve requires both images to be the same dimensions. Resize down if needed.
        ScaleDown(src_image);
        ScaleDown(dst_image);
        is_src_rescaled = True(src_image.flags & ImageFlagBits::Rescaled);
        is_dst_rescaled = True(dst_image.flags & ImageFlagBits::Rescaled);
    }
    const Settings::ResolutionScalingInfo & resolution = videoSettings.resolution_info;
    const auto scale_region = [&](Region2D & region) {
        region.start.x = resolution.ScaleUp(region.start.x);
        region.start.y = resolution.ScaleUp(region.start.y);
        region.end.x = resolution.ScaleUp(region.end.x);
        region.end.y = resolution.ScaleUp(region.end.y);
    };

    const SubresourceRange src_range{.base = src_base.value(), .extent = {1, 1}};
    const ImageViewInfo src_view_info(ImageViewType::e2D, images.src_format, src_range);
    const ImageViewId src_view_id = FindOrEmplaceImageView(src_id, src_view_info);
    const auto [src_samples_x, src_samples_y] = SamplesLog2(src_image.info.num_samples);
    Region2D src_region{
        Offset2D{.x = copy.src_x0 >> src_samples_x, .y = copy.src_y0 >> src_samples_y},
        Offset2D{.x = copy.src_x1 >> src_samples_x, .y = copy.src_y1 >> src_samples_y},
    };
    if (is_src_rescaled)
    {
        scale_region(src_region);
    }

    const SubresourceRange dst_range{.base = dst_base.value(), .extent = {1, 1}};
    const ImageViewInfo dst_view_info(ImageViewType::e2D, images.dst_format, dst_range);
    const auto [dst_framebuffer_id, dst_view_id] = RenderTargetFromImage(dst_id, dst_view_info);
    const auto [dst_samples_x, dst_samples_y] = SamplesLog2(dst_image.info.num_samples);
    Region2D dst_region{
        Offset2D{.x = copy.dst_x0 >> dst_samples_x, .y = copy.dst_y0 >> dst_samples_y},
        Offset2D{.x = copy.dst_x1 >> dst_samples_x, .y = copy.dst_y1 >> dst_samples_y},
    };
    if (is_dst_rescaled)
    {
        scale_region(dst_region);
    }

    Framebuffer * const dst_framebuffer = &slot_framebuffers[dst_framebuffer_id];
    // Image blits cannot reinterpret formats, so BlitImage may draw to the framebuffer instead.
    ImageView & dst_view = slot_image_views[dst_view_id];
    ImageView & src_view = slot_image_views[src_view_id];
    runtime.BlitImage(dst_framebuffer, dst_view, src_view, dst_region, src_region, copy.filter,
                      copy.operation);
    // Fermi2D already called PrepareImage(dst_id, true, false) -> MarkModification ->
    // QueuePreemptiveDownload, so observed destinations are queued once per batch.
    return true;
}

template <class P>
std::pair<typename P::ImageView *, bool> TextureCache<P>::TryFindFramebufferImageView(
    const Tegra::FramebufferConfig & config, DAddr cpu_addr)
{
    const TextureCacheCPUMap::iterator it = page_table.find(cpu_addr >> YUZU_PAGEBITS);
    if (it == page_table.end())
    {
        return {};
    }
    const std::vector<ImageMapId> & image_map_ids = it->second;
    boost::container::small_vector<ImageId, 4> valid_image_ids;
    for (const ImageMapId map_id : image_map_ids)
    {
        const ImageMapView & map = slot_map_views[map_id];
        const ImageBase & image = slot_images[map.image_id];
        if (image.cpu_addr != cpu_addr)
        {
            continue;
        }
        if (image.image_view_ids.empty())
        {
            continue;
        }
        valid_image_ids.push_back(map.image_id);
    }

    const auto view_format = [&]() {
        switch (config.pixel_format)
        {
        case VideoPixelFormat::Rgb565:
            return PixelFormat::R5G6B5_UNORM;
        case VideoPixelFormat::Bgra8888:
            return PixelFormat::B8G8R8A8_UNORM;
        default:
            return PixelFormat::A8B8G8R8_UNORM;
        }
    }();

    const auto GetImageViewForFramebuffer = [&](ImageId image_id) {
        ImageViewInfo info{ImageViewType::e2D, view_format};
        if (config.blending == VideoBlendMode::Opaque)
        {
            info.x_source = static_cast<uint8_t>(SwizzleSource::R);
            info.y_source = static_cast<uint8_t>(SwizzleSource::G);
            info.z_source = static_cast<uint8_t>(SwizzleSource::B);
            info.w_source = static_cast<uint8_t>(SwizzleSource::OneFloat);
        }
        return std::make_pair(&slot_image_views[FindOrEmplaceImageView(image_id, info)],
                              slot_images[image_id].IsRescaled());
    };

    if (valid_image_ids.size() == 1) [[likely]]
    {
        return GetImageViewForFramebuffer(valid_image_ids.front());
    }

    if (valid_image_ids.size() > 0) [[unlikely]]
    {
        boost::container::small_vector<ImageId, 4>::iterator most_recent = std::ranges::max_element(valid_image_ids, [&](auto a, auto b) {
            return slot_images[a].modification_tick < slot_images[b].modification_tick;
        });
        return GetImageViewForFramebuffer(*most_recent);
    }

    return {};
}

template <class P>
bool TextureCache<P>::HasUncommittedFlushes() const noexcept
{
    return !uncommitted_downloads.empty();
}

template <class P>
bool TextureCache<P>::DownloadsProtected(std::span<const PendingDownload> downloads) {
#if defined(__APPLE__)
    // Native reads of images download them synchronously, but not without reactive flushing
    return downloads.empty() || !ReadsBackForCpu();
#else
    if (downloads.empty()) {
        return true;
    }
    // Pages of GPU written images fault on CPU reads, and the fault waits for the pages
    // ProtectCommittedDownloads marks
    if (!device_memory.ProtectsReadCachedPages()) {
        return false;
    }
    // Above the limit, protecting and releasing the pages costs more than the fence wait saves.
    // When readback waits are skipped, read protection is omitted so larger copies stay eligible
    // while still tracking their byte ranges for CPU store ordering.
    const bool skip_wait = Settings::IsReadbackWaitSkipped();
    uint64_t total_bytes = 0;
    return std::ranges::all_of(downloads, [this, &total_bytes, skip_wait](const PendingDownload& download) {
        const ImageBase& image = slot_images[download.object_id];
        total_bytes += image.guest_size_bytes;
        return False(image.flags & ImageFlagBits::Sparse) && image.cpu_addr < (1ULL << 40) &&
               (skip_wait || total_bytes <= MAX_PROTECTED_DOWNLOAD_BYTES);
    });
#endif
}

template <class P>
void TextureCache<P>::ProtectCommittedDownloads() {
    boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& protected_ranges = pending_protected_ranges.emplace_back();
    bool is_protected = DownloadsProtected(uncommitted_downloads);
#if !defined(__APPLE__)
    boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& read_cached_ranges =
        pending_read_cached_ranges.emplace_back();
    const bool skip_wait = Settings::IsReadbackWaitSkipped();
    bool mark_read_cached = is_protected && !skip_wait;
    VideoCommon::RareReadbacks::Ranges rare_ranges;
    if (is_protected) {
        for (const PendingDownload& download : uncommitted_downloads) {
            const ImageBase& image = slot_images[download.object_id];
            protected_ranges.emplace_back(image.cpu_addr, image.guest_size_bytes);
        }
        // Only the rare ranges wait for the copy. Above the limit, the fence waits instead.
        const uint64_t rare_bytes =
            skip_wait ? VideoCommon::RareReadbacks::CollectRare(
                            {protected_ranges.data(), protected_ranges.size()}, rare_ranges)
                      : 0;
        if (rare_bytes > MAX_PROTECTED_DOWNLOAD_BYTES) [[unlikely]] {
            is_protected = false;
            protected_ranges.clear();
        } else if (rare_bytes != 0) [[unlikely]] {
            mark_read_cached = true;
        }
    }
#endif
    pending_unprotected_downloads.push_back(!is_protected);
    unprotected_downloads += is_protected ? 0 : 1;
#if !defined(__APPLE__)
    if (!is_protected) {
        return;
    }
    if (coherence_manager) {
        coherence_manager->ProtectDownloads(Coherence::Manager::ProtectedDomain::Image,
                                            protected_ranges);
    }
    if (mark_read_cached) {
        if (skip_wait) {
            VideoCommon::CoalescePageRanges(read_cached_ranges, rare_ranges);
        } else {
            VideoCommon::CoalescePageRanges(read_cached_ranges, protected_ranges);
        }
        if (!read_cached_ranges.empty()) {
            full_read_cached_batches.fetch_add(1, std::memory_order_release);
            for (const auto& [addr, size] : read_cached_ranges) {
                device_memory.UpdatePagesReadCachedCount(addr, size, 1);
            }
        }
    }
#endif
}

template <class P>
void TextureCache<P>::ReleaseDownloadProtection() {
    unprotected_downloads -= pending_unprotected_downloads.front() ? 1 : 0;
    pending_unprotected_downloads.pop_front();
    const boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& released_ranges = pending_protected_ranges.front();
#if !defined(__APPLE__)
    const boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& read_cached_ranges =
        pending_read_cached_ranges.front();
    const bool release_read_cached = !read_cached_ranges.empty();
    for (const auto& [addr, size] : read_cached_ranges) {
        device_memory.QueueReadCachedRelease(addr, size);
    }
#else
    for (const auto& [addr, size] : released_ranges) {
        device_memory.QueueReadCachedRelease(addr, size);
    }
#endif
    if (!released_ranges.empty()) {
        if (coherence_manager) {
            coherence_manager->ReleaseProtectedDownloads(
                Coherence::Manager::ProtectedDomain::Image, released_ranges);
        }
#if !defined(__APPLE__)
        if (release_read_cached) {
            full_read_cached_batches.fetch_sub(1, std::memory_order_release);
        }
#endif
    }
#if !defined(__APPLE__)
    else if (release_read_cached) {
        full_read_cached_batches.fetch_sub(1, std::memory_order_release);
    }
    pending_read_cached_ranges.pop_front();
#endif
    pending_protected_ranges.pop_front();
}

template <class P>
bool TextureCache<P>::TryDownloadObservedImage(Image & image, AsyncBuffer & map,
                                               PendingDownload & download)
{
    constexpr bool enabled = OBSERVED_READBACK;
    const ImageInfo & info = image.info;
    const bool pages_are_observed = info.forced_flushed;
    if (!enabled || !pages_are_observed || info.type != ImageType::e2D || info.resources.levels != 1 ||
        info.resources.layers != 1 || info.size.depth != 1 || info.block.depth != 0 ||
        info.tile_width_spacing != 0 || info.num_samples != 1 ||
        info.size.width <= 0 || info.size.height <= 0 ||
        uint64_t{info.size.width} * 4 > std::numeric_limits<uint32_t>::max() ||
        BytesPerBlock(info.format) != 4 || GetFormatType(info.format) != SurfaceType::ColorTexture ||
        True(image.flags & (ImageFlagBits::Sparse | ImageFlagBits::Remapped))) return false;
    const std::optional<size_t> address_space = ImageAddressSpace(image);
    if (!address_space) return false;
    const AddressSpaceMap::iterator owner = address_spaces.find(*address_space);
    if (owner == address_spaces.end()) return false;
    const std::optional<DAddr> address = owner->second.gpu_memory->GpuToCpuAddress(image.gpu_addr, image.guest_size_bytes);
    if (!address || *address != image.cpu_addr) return false;
    const uint64_t linear_bytes = uint64_t{info.size.width} * info.size.height * 4;
    if (image.unswizzled_size_bytes < linear_bytes) return false;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    readback_pages.ForEachRange(image.cpu_addr, image.guest_size_bytes, download.observation_serial,
                                [&](uint64_t offset, uint64_t size) { ranges.emplace_back(offset, size); });
    const std::optional<std::vector<ObservedReadbackRect>> plan = PlanObservedReadback(info.size.width * 4, info.size.height,
                                           MipBlockSize(info, 0).height, ranges);
    if (!plan) return false;
    boost::container::small_vector<BufferImageCopy, 16> copies;
    uint64_t transferred{};
    for (const ObservedReadbackRect & rect : *plan)
    {
        copies.push_back({
            .buffer_offset = (uint64_t{rect.y} * info.size.width + rect.x) * 4,
            .buffer_size = (uint64_t{rect.height - 1} * info.size.width + rect.width) * 4,
            .buffer_row_length = static_cast<uint32_t>(info.size.width),
            .buffer_image_height = static_cast<uint32_t>(info.size.height),
            .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
            .image_offset = {static_cast<int32_t>(rect.x), static_cast<int32_t>(rect.y), 0},
            .image_extent = {rect.width, rect.height, 1},
        });
        transferred += uint64_t{rect.width} * rect.height * 4;
    }
    if (!copies.empty()) image.DownloadMemory(map, copies);
    // Until retirement, observations can only be removed by the serial filter.
    // A newly observed page must take the synchronous full-copy route first.
    download.observed_partial = true;
    download.observed_address_space = *address_space;
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    if (profile)
    {
        using Clock = std::chrono::steady_clock;
        static thread_local Clock::time_point reported = Clock::now();
        static thread_local uint64_t images{}, full{}, partial{}, rectangles{};
        ++images;
        full += linear_bytes;
        partial += transferred;
        rectangles += copies.size();
        const Clock::time_point now = Clock::now();
        if (now - reported >= std::chrono::seconds(5))
        {
            std::fprintf(stderr, "[NCE-GPU-COPY-PLAN] interval=%.6f images=%llu rectangles=%llu full_MiB=%.3f copied_MiB=%.3f end_s=%.6f\n",
                         std::chrono::duration<double>(now - reported).count(),
                         (unsigned long long)images, (unsigned long long)rectangles,
                         static_cast<double>(full) / 1048576.0, static_cast<double>(partial) / 1048576.0,
                         std::chrono::duration<double>(now.time_since_epoch()).count());
            images = full = partial = rectangles = 0;
            reported = now;
        }
    }
    return true;
}

template <class P>
void TextureCache<P>::CommitAsyncFlushes()
{
    for (PendingDownload & download : uncommitted_downloads)
    {
        download.observation_serial = readback_pages.Serial();
        Image & image = slot_images[download.object_id];
        image.flags &= ~ImageFlagBits::DownloadQueued;
        download.modification_tick = image.modification_tick;
        download.gpu_write_tick = image.gpu_write_tick;
    }
    ProtectCommittedDownloads();
    // This is intentionally passing the value by copy
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS)
    {
        std::vector<PendingDownload> & download_ids = uncommitted_downloads;
        if (download_ids.empty())
        {
            committed_downloads.emplace_back(std::move(uncommitted_downloads));
            uncommitted_downloads.clear();
            async_buffers.emplace_back();
            return;
        }
        size_t total_size_bytes = 0;
        for (PendingDownload & download_info : download_ids)
        {
            download_info.staging_bytes =
                Common::AlignUp(slot_images[download_info.object_id].unswizzled_size_bytes, 64);
            total_size_bytes += download_info.staging_bytes;
            download_info.async_buffer_id = 0;
        }

        for (AsyncBuffer & buffer : async_buffers_death_ring)
        {
            runtime.FreeDeferredStagingBuffer(buffer);
        }
        async_buffers_death_ring.clear();

        AsyncBuffer download_map = runtime.DownloadStagingBuffer(total_size_bytes, true);
        for (PendingDownload & download_info : download_ids)
        {
            Image & image = slot_images[download_info.object_id];
            if (!TryDownloadObservedImage(image, download_map, download_info))
            {
                const boost::container::small_vector<BufferImageCopy, 16> copies =
                    FullDownloadCopies(image.info);
                image.DownloadMemory(download_map, copies);
            }
            download_map.offset += download_info.staging_bytes;
        }
        async_buffers.emplace_back().emplace_back(download_map);
    }
    committed_downloads.emplace_back(std::move(uncommitted_downloads));
    uncommitted_downloads.clear();
}

template <class P>
void TextureCache<P>::MarkReadbackSynchronized(Image & image)
{
    constexpr bool enabled = OBSERVED_READBACK;
    if (!enabled) return;
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        if (image.cpu_addr < ~(1ULL << 40))
            readback_pages.MarkSynchronized(image.cpu_addr, image.guest_size_bytes);
    }
    else
    {
        ForEachSparseSegment(image, [this](GPUVAddr, DAddr address, size_t size) {
            readback_pages.MarkSynchronized(address, size);
        });
    }
}

template <class P>
bool TextureCache<P>::PublishObservedReadback(const ImageBase & image,
                                              std::span<const BufferImageCopy> copies,
                                              std::span<const uint8_t> memory, uint64_t observation_serial,
                                              Tegra::MemoryManager * publication_memory)
{
    constexpr bool enabled = OBSERVED_READBACK;
    const ImageInfo & info = image.info;
    const bool pages_are_observed = info.forced_flushed;
    if (!enabled || !pages_are_observed || info.type != ImageType::e2D || info.resources.levels != 1 ||
        info.resources.layers != 1 || info.size.depth != 1 || info.block.depth != 0 ||
        info.tile_width_spacing != 0 || info.num_samples != 1 ||
        BytesPerBlock(info.format) != 4 || copies.size() != 1 ||
        True(image.flags & ImageFlagBits::Sparse)) return false;
    Tegra::MemoryManager * const memory_owner = publication_memory ? publication_memory : gpu_memory;
    const std::optional<DAddr> address = memory_owner->GpuToCpuAddress(image.gpu_addr, image.guest_size_bytes);
    if (!address || *address != image.cpu_addr) return false;
    const BufferImageCopy & copy = copies.front();
    if (copy.image_offset.x != 0 || copy.image_offset.y != 0 || copy.image_offset.z != 0 ||
        copy.image_extent != info.size) return false;
    const uint64_t linear_bytes = uint64_t{info.size.width} * info.size.height * 4;
    if (copy.buffer_offset > memory.size() || linear_bytes > memory.size() - copy.buffer_offset)
        return false;
    const std::span<const uint8_t> input = memory.subspan(copy.buffer_offset, linear_bytes);
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = profile ? Clock::now() : Clock::time_point{};
    uint64_t published{};
    readback_pages.ForEachRange(image.cpu_addr, image.guest_size_bytes, observation_serial,
                                [&](uint64_t offset, uint64_t size) {
                                    published += size;
                                    struct RangeCtx
                                    {
                                        std::span<const uint8_t> input;
                                        uint32_t stride;
                                        uint32_t height;
                                        uint32_t block_height;
                                        uint64_t offset;
                                    };
                                    RangeCtx ctx{input, info.size.width * 4, info.size.height,
                                                 MipBlockSize(info, 0).height, offset};
                                    const auto swizzle_cb = [](uint8_t * dst, uint64_t dst_size, void * user) {
                                        const RangeCtx & c = *static_cast<const RangeCtx *>(user);
                                        Tegra::Texture::Swizzle2DRange(
                                            std::span<uint8_t>(dst, static_cast<size_t>(dst_size)),
                                            c.input, c.stride, c.height, c.block_height, c.offset);
                                    };
                                    if (!memory_owner->TryRunInPlaceGpuReadback(
                                            image.gpu_addr + offset, size, swizzle_cb, &ctx))
                                    {
                                        swizzle_data_buffer.resize_destructive(size);
                                        memory_owner->ReadBlockUnsafe(
                                            image.gpu_addr + offset, swizzle_data_buffer.data(), size);
                                        Tegra::Texture::Swizzle2DRange(
                                            std::span<uint8_t>(swizzle_data_buffer.data(), size), input,
                                            info.size.width * 4, info.size.height,
                                            MipBlockSize(info, 0).height, offset);
                                        memory_owner->WriteBlockForGpuReadback(
                                            image.gpu_addr + offset, swizzle_data_buffer.data(), size);
                                    }
                                    if (coherence_manager)
                                    {
                                        coherence_manager->Readbacks().Record(image.cpu_addr + offset, size,
                                                                              image.resource_uid.Get());
                                    }
                                });
    if (profile)
    {
        static thread_local uint64_t images{}, bytes{}, full_bytes{};
        static thread_local double conversion_ms{};
        static thread_local Clock::time_point reported = Clock::now();
        const Clock::time_point now = Clock::now();
        ++images;
        bytes += published;
        full_bytes += linear_bytes;
        conversion_ms += std::chrono::duration<double, std::milli>(now - started).count();
        if (now - reported >= std::chrono::seconds(5))
        {
            std::fprintf(stderr, "[NCE-OBSERVED] interval=%.3f images=%llu published_KiB=%.3f full_MiB=%.3f conversion_ms=%.3f\n",
                         std::chrono::duration<double>(now - reported).count(),
                         (unsigned long long)images, static_cast<double>(bytes) / 1024.0,
                         static_cast<double>(full_bytes) / 1048576.0, conversion_ms);
            images = bytes = full_bytes = 0;
            conversion_ms = 0;
            reported = now;
        }
    }
    return true;
}

template <class P>
TextureCache<P>::NewerOverlapGuard::NewerOverlapGuard(TextureCache & cache_, ImageId id,
                                                      const ImageBase & image, uint64_t write_tick) : cache{cache_}
{
    if (True(image.flags & ImageFlagBits::Sparse))
    {
        return;
    }
    boost::container::small_vector<std::pair<DAddr, DAddr>, 4> ranges;
    cache.ForEachImageInRegion(image.cpu_addr, image.guest_size_bytes,
                               [&](ImageId other_id, ImageBase & other) {
                                   // Guest memory only holds the newer bytes once they were written back. Until then the
                                   // image written back may hold them itself, copied by an alias synchronization.
                                   if (other_id == id || False(other.flags & ImageFlagBits::GpuModified) ||
                                       True(other.flags & ImageFlagBits::Sparse) || other.gpu_write_tick <= write_tick ||
                                       other.published_tick < other.gpu_write_tick)
                                   {
                                       return;
                                   }
                                   const DAddr begin = std::max<DAddr>(image.cpu_addr, other.cpu_addr);
                                   const DAddr end = std::min<DAddr>(image.cpu_addr_end, other.cpu_addr_end);
                                   if (begin >= end)
                                   {
                                       return;
                                   }
                                   const auto save = [&](DAddr lo, DAddr hi) { ranges.emplace_back(lo, hi); };
                                   if (!other.published_observed_pages)
                                   {
                                       save(begin, end);
                                       return;
                                   }
                                   // Only the pages the CPU observed were written back
                                   constexpr DAddr page_size = ReadbackPageTracker::PAGE_SIZE;
                                   DAddr run = begin;
                                   for (DAddr page = Common::AlignDown(begin, page_size); page < end; page += page_size)
                                   {
                                       const DAddr lo = std::max(page, begin);
                                       const DAddr hi = std::min(page + page_size, end);
                                       if (!cache.readback_pages.Contains(page, page_size))
                                       {
                                           if (run < lo)
                                           {
                                               save(run, lo);
                                           }
                                           run = hi;
                                       }
                                   }
                                   if (run < end)
                                   {
                                       save(run, end);
                                   }
                               });
    // Saving and restoring ranges that span the whole image only copies bytes for nothing
    covered = RangesCover(ranges, image.cpu_addr, image.cpu_addr_end);
    if (covered)
    {
        return;
    }
    for (const auto & [lo, hi] : ranges)
    {
        auto & [address, bytes] = saved.emplace_back(lo, std::vector<uint8_t>(hi - lo));
        cache.device_memory.ReadBlockUnsafe(address, bytes.data(), bytes.size());
    }
}

template <class P>
TextureCache<P>::NewerOverlapGuard::~NewerOverlapGuard()
{
    for (const auto & [address, bytes] : saved)
    {
        cache.device_memory.WriteBlockUnsafe(address, bytes.data(), bytes.size());
    }
}

template <class P>
void TextureCache<P>::PopAsyncFlushes()
{
    if (committed_downloads.empty())
    {
        return;
    }
    if constexpr (IMPLEMENTS_ASYNC_DOWNLOADS)
    {
        const std::vector<PendingDownload> & download_ids = committed_downloads.front();
        if (download_ids.empty())
        {
            ReleaseDownloadProtection();
            committed_downloads.pop_front();
            async_buffers.pop_front();
            return;
        }
        std::vector<AsyncBuffer> download_map = std::move(async_buffers.front());
        for (size_t i = download_ids.size(); i > 0; i--)
        {
            const PendingDownload & download_info = download_ids[i - 1];
            AsyncBuffer & download_buffer = download_map[download_info.async_buffer_id];
            download_buffer.offset -= download_info.staging_bytes;
            if (download_info.discarded)
            {
                continue;
            }
            ImageBase & image = slot_images[download_info.object_id];
            const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
            std::span<uint8_t> download_span =
                download_buffer.mapped_span.subspan(download_buffer.offset);
            if (False(image.flags & ImageFlagBits::Remapped))
            {
                NewerOverlapGuard guard{*this, download_info.object_id, image,
                                        download_info.gpu_write_tick};
                bool published = true;
                bool observed_pages = true;
                if (guard.Covered())
                {
                    // Newer writes already in guest memory replace every byte of this copy,
                    // so guest memory is not older than this image anywhere
                    observed_pages = false;
                }
                else if (download_info.observed_partial)
                {
                    // Never fall back to a full swizzle of a partially initialized
                    // staging buffer. Use this image's original address space even
                    // if another GPU channel is currently bound.
                    published = false;
                    const AddressSpaceMap::iterator owner = address_spaces.find(download_info.observed_address_space);
                    if (owner != address_spaces.end())
                    {
                        const std::optional<DAddr> address = owner->second.gpu_memory->GpuToCpuAddress(
                            image.gpu_addr, image.guest_size_bytes);
                        if (address && *address == image.cpu_addr)
                        {
                            published = PublishObservedReadback(
                                image, copies, download_span, download_info.observation_serial,
                                owner->second.gpu_memory);
                            ASSERT(published);
                        }
                    }
                }
                else if (!PublishObservedReadback(image, copies, download_span,
                                                  download_info.observation_serial))
                {
                    if (Tegra::MemoryManager * const image_memory = ImageGpuMemory(image))
                    {
                        WriteBackImage(*image_memory, image, copies, download_span);
                    }
                    else
                    {
                        published = false;
                    }
                    observed_pages = false;
                }
                if (published && download_info.modification_tick >= image.published_tick)
                {
                    image.published_tick = download_info.modification_tick;
                    image.published_observed_pages = observed_pages;
                    RefreshUnpublishedRead(image.cpu_addr, image.guest_size_bytes);
                }
            }
        }
        for (AsyncBuffer & download_buffer : download_map)
        {
            async_buffers_death_ring.emplace_back(download_buffer);
        }
        // Published: CPU reads may go on
        ReleaseDownloadProtection();
        committed_downloads.pop_front();
        async_buffers.pop_front();
    }
    else
    {
        const std::vector<PendingDownload> & download_ids = committed_downloads.front();
        if (download_ids.empty())
        {
            ReleaseDownloadProtection();
            committed_downloads.pop_front();
            return;
        }
        size_t total_size_bytes = 0;
        for (const PendingDownload & download_info : download_ids)
        {
            if (!download_info.discarded)
            {
                total_size_bytes += slot_images[download_info.object_id].unswizzled_size_bytes;
            }
        }
        AsyncBuffer download_map = runtime.DownloadStagingBuffer(total_size_bytes);
        const size_t original_offset = download_map.offset;
        for (const PendingDownload & download_info : download_ids)
        {
            if (download_info.discarded)
            {
                continue;
            }
            Image & image = slot_images[download_info.object_id];
            const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
            image.DownloadMemory(download_map, copies);
            download_map.offset += image.unswizzled_size_bytes;
        }
        // Wait for downloads to finish
        runtime.Finish();
        download_map.offset = original_offset;
        std::span<uint8_t> download_span = download_map.mapped_span;
        for (const PendingDownload & download_info : download_ids)
        {
            if (download_info.discarded)
            {
                continue;
            }
            const ImageBase & image = slot_images[download_info.object_id];
            const boost::container::small_vector<BufferImageCopy, 16> copies = FullDownloadCopies(image.info);
            if (False(image.flags & ImageFlagBits::Remapped))
            {
                NewerOverlapGuard guard{*this, download_info.object_id, image,
                                        download_info.gpu_write_tick};
                if (!guard.Covered())
                {
                    if (Tegra::MemoryManager * const image_memory = ImageGpuMemory(image))
                    {
                        WriteBackImage(*image_memory, image, copies, download_span);
                    }
                }
            }
            download_map.offset += image.unswizzled_size_bytes;
            download_span = download_span.subspan(image.unswizzled_size_bytes);
        }
        ReleaseDownloadProtection();
        committed_downloads.pop_front();
    }
}

template <class P>
ImageId TextureCache<P>::DmaImageId(const VideoCommon::IR::ImageCopy & copy_info,
                                    const VideoCommon::IR::ImageOperand & operand, bool is_upload)
{
    const ImageInfo dst_info(operand);
    const ImageId dst_id = FindDMAImage(dst_info, operand.address);
    if (!dst_id)
    {
        return NULL_IMAGE_ID;
    }
    Image & image = slot_images[dst_id];
    if (False(image.flags & ImageFlagBits::GpuModified))
    {
        // No need to waste time on an image that's synced with guest
        return NULL_IMAGE_ID;
    }
    if (image.info.type == ImageType::e3D || True(image.flags & ImageFlagBits::MergedRows))
    {
        // Don't accelerate 3D images, nor images whose rows are not those of the guest.
        return NULL_IMAGE_ID;
    }
    if (!is_upload && !image.info.dma_downloaded && !device_memory.ProtectsReadCachedPages())
    {
        // The guest could read the copy before it lands: the first one is made on the CPU.
        image.info.dma_downloaded = true;
        return NULL_IMAGE_ID;
    }
    const std::optional<SubresourceBase> base = image.TryFindBase(operand.address);
    if (!base)
    {
        return NULL_IMAGE_ID;
    }
    // The guest can reuse the memory of a smaller image: a host copy must stay inside the image.
    const uint64_t bpp = BytesPerBlock(image.info.format);
    const uint64_t right = (uint64_t{operand.params.origin.x} + copy_info.length_x) * operand.bytes_per_pixel;
    const uint64_t bottom = uint64_t{operand.params.origin.y} + copy_info.length_y;
    if (right > uint64_t{std::max(image.info.size.width >> base->level, 1U)} * bpp ||
        bottom > std::max(image.info.size.height >> base->level, 1U))
    {
        return NULL_IMAGE_ID;
    }
    return dst_id;
}

template <class P>
bool TextureCache<P>::DmaImageToImage(const VideoCommon::IR::ImageCopy & copy_info,
                                      const VideoCommon::IR::ImageOperand & src,
                                      const VideoCommon::IR::ImageOperand & dst)
{
    // The caller has checked the complete, non-remapped 2D layout and excluded
    // buffer-cache registrations while holding both cache locks.
    const VideoCommon::IR::ImageLayout & s = src.params;
    const VideoCommon::IR::ImageLayout & d = dst.params;
    const ImageId src_id = FindDMAImage(ImageInfo(src), src.address);
    if (!src_id)
    {
        return false;
    }
    const ImageId dst_id = FindDMAImage(ImageInfo(dst), dst.address);
    if (!dst_id || src_id == dst_id)
    {
        return false;
    }
    const Image & src_image = slot_images[src_id];
    const Image & dst_image = slot_images[dst_id];
    const ImageFlagBits unsupported = ImageFlagBits::BadOverlap | ImageFlagBits::Converted |
                             ImageFlagBits::AsynchronousDecode | ImageFlagBits::Rescaled |
                             ImageFlagBits::Remapped | ImageFlagBits::Sparse |
                             ImageFlagBits::IsDecoding;
    const uint32_t bpp = VideoCore::Surface::BytesPerBlock(src_image.info.format);
    if (False(src_image.flags & ImageFlagBits::GpuModified) ||
        True(src_image.flags & unsupported) || True(dst_image.flags & unsupported) ||
        src_image.info.format != dst_image.info.format ||
        GetFormatType(src_image.info.format) != SurfaceType::ColorTexture ||
        !src_image.aliased_images.empty() || !dst_image.aliased_images.empty() ||
        !src_image.overlapping_images.empty() || !dst_image.overlapping_images.empty() ||
        src_image.info.size.depth != 1 || dst_image.info.size.depth != 1 ||
        src_image.info.type != ImageType::e2D || dst_image.info.type != ImageType::e2D ||
        src_image.info.is_sparse || dst_image.info.is_sparse ||
        src_image.info.tile_width_spacing != 0 || dst_image.info.tile_width_spacing != 0 ||
        src_image.info.num_samples != 1 || dst_image.info.num_samples != 1 ||
        src_image.info.resources.levels != 1 || dst_image.info.resources.levels != 1 ||
        src_image.info.resources.layers != 1 || dst_image.info.resources.layers != 1 ||
        src_image.gpu_addr != src.address || dst_image.gpu_addr != dst.address ||
        src_image.gpu_page_table_index != channel_state->gpu_page_table_index ||
        dst_image.gpu_page_table_index != channel_state->gpu_page_table_index ||
        src_image.info.block.width != s.block_size.width ||
        src_image.info.block.height != s.block_size.height ||
        src_image.info.block.depth != s.block_size.depth ||
        dst_image.info.block.width != d.block_size.width ||
        dst_image.info.block.height != d.block_size.height ||
        dst_image.info.block.depth != d.block_size.depth ||
        src_image.info.size.width != dst_image.info.size.width ||
        src_image.info.size.height != dst_image.info.size.height ||
        uint64_t{src_image.info.size.width} * bpp != copy_info.length_x ||
        src_image.info.size.height != copy_info.length_y ||
        VideoCore::Surface::DefaultBlockWidth(src_image.info.format) != 1 ||
        VideoCore::Surface::DefaultBlockHeight(src_image.info.format) != 1)
    {
        return false;
    }

    // Host copy commands must not overlap physically aliased source and target.
    const uint64_t size = src_image.guest_size_bytes;
    const std::optional<DAddr> cpu_src = gpu_memory->GpuToCpuAddress(src.address);
    const std::optional<DAddr> cpu_dst = gpu_memory->GpuToCpuAddress(dst.address);
    if (!size || size != dst_image.guest_size_bytes || !cpu_src || !cpu_dst ||
        gpu_memory->MaxContinuousRange(src.address, size) != size ||
        gpu_memory->MaxContinuousRange(dst.address, size) != size)
    {
        return false;
    }
    const uint8_t * src_ptr = device_memory.GetSpan(*cpu_src, size);
    const uint8_t * dst_ptr = device_memory.GetSpan(*cpu_dst, size);
    if (!src_ptr || !dst_ptr)
    {
        return false;
    }
    const uintptr_t src_host = reinterpret_cast<uintptr_t>(src_ptr);
    const uintptr_t dst_host = reinterpret_cast<uintptr_t>(dst_ptr);
    const uintptr_t distance = src_host < dst_host ? dst_host - src_host : src_host - dst_host;
    if (distance < size)
    {
        return false;
    }

    PrepareImage(src_id, false, false);
    // Every destination texel is overwritten. Do not upload CPU-dirty contents
    // which would immediately be discarded. Aliases were excluded above so
    // PrepareImage cannot rescale either image after the eligibility checks.
    PrepareImage(dst_id, true, true);
    ImageCopy copy{
        .src_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
        .dst_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
        .src_offset = {},
        .dst_offset = {},
        .extent = {.width = src_image.info.size.width,
                   .height = src_image.info.size.height,
                   .depth = 1},
    };
    CopyImage(dst_id, src_id, {copy});
    return true;
}

template <class P>
bool TextureCache<P>::IsRescaling() const noexcept
{
    return is_rescaling;
}

template <class P>
bool TextureCache<P>::IsRescaling(const ImageViewBase & image_view) const noexcept
{
    if (!videoSettings.resolution_info.active || image_view.type == ImageViewType::Buffer)
    {
        return false;
    }
    const ImageBase & image = slot_images[image_view.image_id];
    return True(image.flags & ImageFlagBits::Rescaled);
}

template <class P>
bool TextureCache<P>::HasUnpublishedReadImage(DAddr addr, size_t size)
{
    constexpr bool observed = OBSERVED_READBACK;
    bool unpublished = false;
    ForEachImageInRegion(addr, size, [&](ImageId, ImageBase & image) {
        if (False(image.flags & ImageFlagBits::GpuModified) || !image.info.forced_flushed)
        {
            return false;
        }
        // A publication of the pages the CPU observed leaves the others older
        const DAddr begin = std::max<DAddr>(addr, image.cpu_addr);
        const DAddr end = std::min<DAddr>(addr + size, image.cpu_addr_end);
        if (image.published_tick >= image.modification_tick &&
            (!observed || !image.published_observed_pages || begin >= end ||
             readback_pages.Contains(begin, end - begin)))
        {
            return false;
        }
        unpublished = true;
        return true;
    });
    return unpublished;
}

template <class P>
bool TextureCache<P>::ObserveReadImages(DAddr addr, size_t size)
{
    constexpr bool observed = OBSERVED_READBACK;
    if (!observed)
    {
        return HasUnpublishedReadImage(addr, size);
    }
    bool read_image = false;
    ForEachImageInRegion(addr, size, [&](ImageId, ImageBase & image) {
        read_image = True(image.flags & ImageFlagBits::GpuModified) && image.info.forced_flushed;
        return read_image;
    });
    if (!read_image)
    {
        return false;
    }
    const DAddr begin = Common::AlignDown(addr, ReadbackPageTracker::PAGE_SIZE);
    const DAddr end = Common::AlignUp(addr + size, ReadbackPageTracker::PAGE_SIZE);
    // An observed page is current up to the last publication, like a preemptive read of it.
    // Unless GPU readback is exact (high accuracy without fast GPU readback), a fence can
    // signal before the copy of a later GPU write is published, so such a page may lag one
    // publication behind it. A new page has no asynchronous copy yet and is initialized
    // synchronously. Only pages of images the guest already reads back are observed.
    const bool must_flush = !readback_pages.Contains(begin, end - begin) &&
                            HasUnpublishedReadImage(begin, end - begin);
    readback_pages.Observe(begin, end - begin);
    return must_flush;
}

template <class P>
bool TextureCache<P>::IsRegionGpuModified(DAddr addr, size_t size)
{
    bool is_modified = false;
    ForEachImageInRegion(addr, size, [&is_modified](ImageId, ImageBase & image) {
        if (False(image.flags & ImageFlagBits::GpuModified) ||
            True(image.flags & ImageFlagBits::CpuModified))
        {
            return false;
        }
        is_modified = true;
        return true;
    });
    return is_modified;
}

template <class P>
std::pair<typename TextureCache<P>::Image *, BufferImageCopy> TextureCache<P>::DmaBufferImageCopy(
    const VideoCommon::IR::ImageCopy & copy_info,
    const VideoCommon::IR::BufferOperand & buffer_operand,
    const VideoCommon::IR::ImageOperand & image_operand, ImageId image_id, bool modifies_image)
{
    const auto [level, base] = PrepareDmaImage(image_id, image_operand.address, modifies_image);
    Image * image = &slot_images[image_id];
    const uint32_t buffer_size = static_cast<uint32_t>(buffer_operand.pitch * buffer_operand.height);
    const uint32_t bpp = VideoCore::Surface::BytesPerBlock(image->info.format);
    const auto convert = [old_bpp = image_operand.bytes_per_pixel, bpp](uint32_t value) {
        return (old_bpp * value) / bpp;
    };
    const uint32_t base_x = convert(image_operand.params.origin.x);
    const uint32_t base_y = image_operand.params.origin.y;
    const uint32_t length_x = convert(copy_info.length_x);
    const uint32_t length_y = copy_info.length_y;

    const BufferImageCopy copy{
        .buffer_offset = 0,
        .buffer_size = buffer_size,
        .buffer_row_length = convert(buffer_operand.pitch),
        .buffer_image_height = buffer_operand.height,
        .image_subresource =
            {
                .base_level = static_cast<int32_t>(level),
                .base_layer = static_cast<int32_t>(base),
                .num_layers = 1,
            },
        .image_offset =
            {
                .x = static_cast<int32_t>(base_x),
                .y = static_cast<int32_t>(base_y),
                .z = 0,
            },
        .image_extent =
            {
                .width = length_x,
                .height = length_y,
                .depth = 1,
            },
    };
    return {image, copy};
}

template <class P>
void TextureCache<P>::DownloadImageIntoBuffer(typename TextureCache<P>::Image * image,
                                              typename TextureCache<P>::BufferType buffer,
                                              size_t buffer_offset,
                                              std::span<const VideoCommon::BufferImageCopy> copies)
{
    // Guest memory readback, write ordering, partial CPU/DMA invalidation, and unmap
    // cancellation are handled by BufferCache via ObtainBuffer(..., FullSynchronize, MarkAsWritten).
    image->DownloadMemory(buffer, buffer_offset, copies);
}

template <class P>
void TextureCache<P>::ClearDirtySpans(ImageBase& image) {
    image.dirty_spans.Clear();
    image.guest_readback_serial = coherence_manager ? coherence_manager->Readbacks().Serial() : 0;
}

template <class P>
void TextureCache<P>::WriteBackImage(Tegra::MemoryManager& image_memory, const ImageBase& image,
                                     std::span<const BufferImageCopy> copies,
                                     std::span<const uint8_t> memory) {
    SwizzleImage(image_memory, image.gpu_addr, image.info, copies, memory, swizzle_data_buffer);
    if (!coherence_manager) {
        return;
    }
    for (const std::pair<DAddr, size_t>& range :
         image_memory.GetSubmappedDeviceRange(image.gpu_addr, image.guest_size_bytes)) {
        coherence_manager->Readbacks().Record(range.first, range.second, image.resource_uid.Get());
    }
}

template <class P>
void TextureCache<P>::RefreshContents(Image & image, ImageId image_id)
{
    if (False(image.flags & ImageFlagBits::CpuModified))
    {
        // Only upload modified images
        return;
    }
    const FrameLog::Part frame_part{FrameTime::Textures};
    const DirtySpanTracker pending_dirty = image.dirty_spans;
    const uint64_t pending_serial = image.guest_readback_serial;
    ClearDirtySpans(image);
    InvalidateAliasPublications(image);
    image.flags &= ~ImageFlagBits::CpuModified;
    if (False(image.flags & ImageFlagBits::Tracked))
    {
        TrackImage(image, image_id);
    }
    else
    {
        UpdateNativeReadTracking(image, image_id);
    }

    if (image.info.num_samples > 1 && !runtime.CanUploadMSAA(image))
    {
        LOG_WARNING(HW_GPU, "MSAA image upload is not supported for format {}",
                    static_cast<uint32_t>(image.info.format));
        runtime.TransitionImageLayout(image);
    }
    else if (True(image.flags & ImageFlagBits::AsynchronousDecode))
    {
        QueueAsyncDecode(image, image_id);
    }
    else if (!UploadSparseImage(image, pending_dirty, pending_serial) &&
             !UploadPartialImageContents(image, pending_dirty, pending_serial) &&
             !UploadInChunks(image))
    {
        // Without memory for it on the GPU now, the CPU converts the image this time
        const bool cpu_converts = True(image.flags & ImageFlagBits::AcceleratedUpload) &&
                                  !runtime.CanAccelerateImageUpload(image);
        if (cpu_converts)
        {
            image.flags &= ~ImageFlagBits::AcceleratedUpload;
        }
        AsyncBuffer staging = runtime.UploadStagingBuffer(MapSizeBytes(image));
        UploadImageContents(image, staging);
        runtime.InsertUploadMemoryBarrier();
        if (cpu_converts)
        {
            image.flags |= ImageFlagBits::AcceleratedUpload;
        }
    }
    MarkHostContents(image);
}

template <class P>
bool TextureCache<P>::UploadPartialImageContents(Image& image, DirtySpanTracker dirty_spans,
                                                 uint64_t readback_serial) {
    constexpr uint64_t max_size = 32_MiB;
    constexpr ImageFlagBits excluded = ImageFlagBits::Sparse | ImageFlagBits::Converted |
                                       ImageFlagBits::AcceleratedUpload | ImageFlagBits::Rescaled |
                                       ImageFlagBits::AsynchronousDecode | ImageFlagBits::MergedRows;
    if (dirty_spans.IsFull() || dirty_spans.Empty() || True(image.flags & excluded) ||
        image.info.num_samples > 1 || !coherence_manager) {
        return false;
    }
    // Vulkan reads the stencil of a combined format at one byte per texel, from the same offset as
    // the depth: which bytes it takes depends on how the upload is split.
    if (VideoCore::Surface::GetFormatType(image.info.format) ==
        VideoCore::Surface::SurfaceType::DepthStencil) {
        return false;
    }
    // The spans are offsets in device memory. Only TIC images get the Sparse flag, so a render
    // target can still be split there: its writes past the first piece are not in the spans.
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(image.gpu_addr);
    if (!device_addr || *device_addr != image.cpu_addr ||
        !gpu_memory->IsContinuousRange(image.gpu_addr, image.guest_size_bytes)) {
        return false;
    }
    // Readbacks of other resources change this guest memory without a WriteMemory
    if (!coherence_manager->Readbacks().ForEachSince(
            readback_serial, image.cpu_addr, image.cpu_addr_end, image.resource_uid.Get(),
            [&](DAddr begin, DAddr end) {
                dirty_spans.Add(static_cast<uint32_t>(begin - image.cpu_addr),
                                static_cast<uint32_t>(end - image.cpu_addr));
            })) {
        return false;
    }
    const uint64_t full_size = MapSizeBytes(image);
    if (image.info.type == ImageType::Linear) {
        const boost::container::small_vector<BufferImageCopy, 16> copies =
            PitchLinearRowCopies(image.info, dirty_spans.Spans());
        if (copies.empty()) {
            return false;
        }
        const uint64_t total_size = copies.back().buffer_offset + copies.back().buffer_size;
        if (total_size >= full_size || total_size > max_size) {
            return false;
        }
        AsyncBuffer staging = runtime.UploadStagingBuffer(total_size);
        for (const BufferImageCopy& copy : copies) {
            const uint64_t guest_offset = static_cast<uint64_t>(copy.image_offset.y) * image.info.pitch;
            gpu_memory->ReadBlockUnsafe(image.gpu_addr + guest_offset,
                                        staging.mapped_span.data() + copy.buffer_offset,
                                        copy.buffer_size);
        }
        image.UploadMemory(staging, copies);
        runtime.InsertUploadMemoryBarrier();
        return true;
    }
    const UnswizzlePlan plan =
        PlanUnswizzleImageSpans(image.gpu_addr, image.info, dirty_spans.Spans());
    if (!plan.layout_valid || plan.copies.empty() || plan.total_host_bytes >= full_size ||
        plan.total_host_bytes > max_size) {
        return false;
    }
    AsyncBuffer staging = runtime.UploadStagingBuffer(plan.total_host_bytes);
    ExecuteUnswizzlePlan(*gpu_memory, plan, staging.mapped_span, swizzle_data_buffer);
    image.UploadMemory(staging, plan.copies);
    runtime.InsertUploadMemoryBarrier();
    return true;
}

template <class P>
bool TextureCache<P>::UploadSparseImage(Image& image, const DirtySpanTracker& dirty_spans,
                                        uint64_t readback_serial) {
    if (!coherence_manager || !CanUploadSparsePages(image)) {
        ASSERT_MSG(!image.tiles, "An image with tiles must be uploaded by pages");
        image.uploaded_spans.reset();
        return false;
    }
    const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> segments =
        gpu_memory->GetSubmappedRange(image.gpu_addr, image.guest_size_bytes);
    DirtySpanTracker changed = dirty_spans;
    for (const auto& [gpu_addr, size] : segments) {
        if (changed.IsFull()) {
            break;
        }
        // Readbacks of other resources change this guest memory without a WriteMemory
        const DAddr cpu_addr = *gpu_memory->GpuToCpuAddress(gpu_addr);
        const GPUVAddr offset = gpu_addr - image.gpu_addr - cpu_addr;
        if (!coherence_manager->Readbacks().ForEachSince(
                readback_serial, cpu_addr, cpu_addr + size, image.resource_uid.Get(),
                [&](DAddr begin, DAddr end) {
                    changed.Add(static_cast<uint32_t>(begin + offset),
                                static_cast<uint32_t>(end + offset));
                })) {
            changed.MarkFull();
        }
    }
    std::vector<DirtyByteSpan> mapped;
    mapped.reserve(segments.size());
    for (const auto& [gpu_addr, size] : segments) {
        const uint32_t begin = static_cast<uint32_t>(gpu_addr - image.gpu_addr);
        if (!mapped.empty() && mapped.back().end == begin) {
            mapped.back().end += static_cast<uint32_t>(size);
        } else {
            mapped.push_back({begin, begin + static_cast<uint32_t>(size)});
        }
    }
    if (image.tiles) {
        if (UpdateTiles(image, mapped)) {
            changed.MarkFull();
        }
        if (!image.uploaded_spans) {
            // New tiles are full of zeros: nothing to clear
            image.uploaded_spans.emplace();
            changed.MarkFull();
        }
    }
    if (changed.IsFull() && image.modification_tick != image.cleared_tick) {
        // Everything the GPU wrote goes away, in the parts without memory too
        image.uploaded_spans.reset();
        image.cleared_tick = image.modification_tick;
    }
    const SparseUploadPlan plan = PlanSparseUpload(image.info, image.guest_size_bytes, changed,
                                                   mapped, image.uploaded_spans);
    ClearSpans(image, plan.cleared);
    UploadSpansInChunks(image, plan.uploaded);
    image.uploaded_spans = std::move(mapped);
    runtime.InsertUploadMemoryBarrier();
    return true;
}

template <class P>
bool TextureCache<P>::WantsTiles(const ImageInfo& info, GPUVAddr gpu_addr) const {
    // Among those CanUploadSparsePages takes, only compressed images: they are never rendered to
    constexpr uint64_t min_size = 4_MiB;
    const uint64_t size = CalculateGuestSizeInBytes(info);
    if (!coherence_manager || size < min_size || info.num_samples != 1 ||
        DefaultBlockWidth(info.format) == 1 || images_without_tiles.contains(gpu_addr) ||
        !PlanUnswizzleImageRows(gpu_addr, info, 0, 1).layout_valid) {
        return false;
    }
    uint64_t mapped_size = 0;
    for (const auto& [address, segment_size] : gpu_memory->GetSubmappedRange(gpu_addr, size)) {
        mapped_size += segment_size;
    }
    return mapped_size <= size / 2;
}

template <class P>
bool TextureCache<P>::UpdateTiles(Image& image, std::span<const DirtyByteSpan> mapped) {
    const bool lacked_memory = image.tiles->LacksMemory();
    if (!lacked_memory && image.uploaded_spans &&
        std::ranges::equal(*image.uploaded_spans, mapped)) {
        return false;
    }
    const uint64_t old_bytes = ImageBaseBytes(image);
    const UnswizzlePlan plan = PlanUnswizzleImageSpans(image.gpu_addr, image.info, mapped);
    const ImageTiles::Change change = image.tiles->Update(plan.copies);
    image.UnbindTiles(change.removed);
    image.BindTiles(change.added);
    if (True(image.flags & ImageFlagBits::Registered)) {
        const uint64_t added_bytes = ImageBaseBytes(image) - old_bytes; // Can wrap around
        tracked_texture_bytes += added_bytes;
        total_used_memory += added_bytes;
    }
    return lacked_memory && std::ranges::any_of(change.added, [&image](uint32_t index) {
               return image.tiles->IsBound(index);
           });
}

template <class P>
void TextureCache<P>::ClearSpans(Image& image, std::span<const DirtyByteSpan> spans) {
    // Compressed formats have no clear command: copy the same small buffer of zeros everywhere
    const UnswizzlePlan plan = PlanClearImageSpans(image.info, spans);
    if (plan.copies.empty()) {
        return; // padding between levels or layers
    }
    image.UploadMemory(runtime.ZeroStagingBuffer(plan.total_host_bytes), plan.copies);
}

template <class P>
void TextureCache<P>::UploadSpansInChunks(Image& image, std::span<const DirtyByteSpan> spans) {
    constexpr uint32_t chunk_size = static_cast<uint32_t>(32_MiB);
    boost::container::small_vector<DirtyByteSpan, 32> chunk;
    uint32_t chunk_bytes = 0;
    const auto upload_chunk = [&] {
        const UnswizzlePlan plan = PlanUnswizzleImageSpans(image.gpu_addr, image.info, chunk);
        chunk.clear();
        chunk_bytes = 0;
        if (plan.copies.empty()) {
            return; // padding between levels or layers
        }
        AsyncBuffer staging = runtime.UploadStagingBuffer(plan.total_host_bytes);
        ExecuteUnswizzlePlan(*gpu_memory, plan, staging.mapped_span, swizzle_data_buffer);
        image.UploadMemory(staging, plan.copies);
    };
    for (DirtyByteSpan span : spans) {
        while (span.begin < span.end) {
            const uint32_t size = std::min(span.end - span.begin, chunk_size - chunk_bytes);
            chunk.push_back({span.begin, span.begin + size});
            span.begin += size;
            chunk_bytes += size;
            if (chunk_bytes == chunk_size) {
                upload_chunk();
            }
        }
    }
    if (!chunk.empty()) {
        upload_chunk();
    }
}

template <class P>
void TextureCache<P>::SaveContents(Image& image) {
    // A remapped image no longer has any guest memory of its own
    if (True(image.flags & ImageFlagBits::Remapped) || !image.IsSafeDownload()) {
        return;
    }
    AsyncBuffer map = runtime.DownloadStagingBuffer(image.unswizzled_size_bytes);
    const boost::container::small_vector<BufferImageCopy, 16> copies =
        FullDownloadCopies(image.info);
    image.DownloadMemory(map, copies);
    runtime.FinishMidDraw();
    WriteBackImage(*gpu_memory, image, copies, map.mapped_span);
}

template <class P>
bool TextureCache<P>::UploadInChunks(Image& image) {
    // A whole upload of a very large image needs a staging buffer of its full size, rounded up to
    // a power of two (1 GiB for 600 MiB of data), which can fail when memory is tight. Split into
    // 32 MiB chunks without flushing the command buffer mid-draw (UpdateRenderTargets can run
    // after Vulkan index/vertex bindings are recorded, so calling runtime.Finish() here would
    // drop those bindings and stall the GPU).
    constexpr uint64_t min_size = 64_MiB;
    constexpr ImageFlagBits excluded = ImageFlagBits::Converted |
                                       ImageFlagBits::AcceleratedUpload | ImageFlagBits::Rescaled;
    if (True(image.flags & excluded) ||
        (image.info.type != ImageType::e2D && image.info.type != ImageType::e3D) ||
        MapSizeBytes(image) < min_size) {
        return false;
    }
    // An image split in memory is read through its GPU addresses, but it must not have holes
    if (True(image.flags & ImageFlagBits::Sparse) &&
        !gpu_memory->IsFullyMappedRange(image.gpu_addr, image.guest_size_bytes)) {
        return false;
    }
    if (!PlanUnswizzleImageRows(image.gpu_addr, image.info, 0, 1).layout_valid) {
        return false; // layout not handled: one staging buffer after all
    }
    const DirtyByteSpan whole_image{0, image.guest_size_bytes};
    UploadSpansInChunks(image, std::span{&whole_image, 1});
    runtime.InsertUploadMemoryBarrier();
    return true;
}

template <class P>
template <typename StagingBuffer>
void TextureCache<P>::UploadImageContents(Image & image, StagingBuffer & staging)
{
    if (eviction_reuploads.HasEvictions()) [[unlikely]]
    {
        eviction_reuploads.NoteExactUpload(image.cpu_addr, image.guest_size_bytes);
    }
    const std::span<uint8_t> mapped_span = staging.mapped_span;
    const GPUVAddr gpu_addr = image.gpu_addr;

    if (True(image.flags & ImageFlagBits::AcceleratedUpload))
    {
        gpu_memory->ReadBlock(gpu_addr, mapped_span.data(), mapped_span.size_bytes(),
                              VideoCommon::CacheType::NoTextureCache);
        const boost::container::small_vector<SwizzleParameters, 16> uploads = FullUploadSwizzles(image.info);
        runtime.AccelerateImageUpload(image, staging, uploads);
        return;
    }

    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> swizzle_data(*gpu_memory, gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);

    const bool converted = True(image.flags & ImageFlagBits::Converted);
    if (True(image.flags & ImageFlagBits::MergedRows) ||
        (converted && image.info.type == ImageType::Linear &&
         VideoCore::Surface::DefaultBlockHeight(image.info.format) == 1)) [[unlikely]]
    {
        unswizzle_data_buffer.resize_destructive(image.unswizzled_size_bytes);
        const std::span<uint8_t> guest_rows{unswizzle_data_buffer};
        boost::container::small_vector<BufferImageCopy, 16> copies =
            UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, guest_rows);
        // Rows only move down when they merge or lose their padding, so a conversion can start
        // from the same buffer
        ReduceImageRows(guest_rows, image.info,
                        HostRowScale(image.info, runtime.MaxImageDimension()),
                        converted ? guest_rows : mapped_span, copies);
        if (converted)
        {
            ImageInfo host_info = image.info;
            host_info.size = copies.front().image_extent;
            ConvertImage(guest_rows, host_info, mapped_span, copies);
        }
        image.UploadMemory(staging, copies);
    }
    else if (converted)
    {
        unswizzle_data_buffer.resize_destructive(image.unswizzled_size_bytes);
        boost::container::small_vector<BufferImageCopy, 16> copies =
            UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, unswizzle_data_buffer);
        ConvertImage(unswizzle_data_buffer, image.info, mapped_span, copies);
        image.UploadMemory(staging, copies);
    }
    else
    {
        const boost::container::small_vector<BufferImageCopy, 16> copies =
            UnswizzleImage(*gpu_memory, gpu_addr, image.info, swizzle_data, mapped_span);
        image.UploadMemory(staging, copies);
    }
}

template <class P>
ImageViewId TextureCache<P>::FindImageView(const TICEntry & config)
{
    if (!IsValidEntry(*gpu_memory, config))
    {
        return NULL_IMAGE_VIEW_ID;
    }
    const auto [pair, is_new] = channel_state->image_views.try_emplace(config);
    ImageViewId & image_view_id = pair->second;
    if (is_new)
    {
        image_view_id = CreateImageView(config);
        if (image_view_id != NULL_IMAGE_VIEW_ID)
        {
            image_view_descriptors.Register(image_view_id, current_channel_id, config);
        }
    }
    return image_view_id;
}

template <class P>
ImageViewId TextureCache<P>::CreateImageView(const TICEntry & config)
{
    const ImageInfo info(config);
    if (info.type == ImageType::Buffer)
    {
        const ImageViewInfo view_info(config, 0);
        return slot_image_views.insert(runtime, info, view_info, config.Address());
    }
    if (!FitsHostImage(info, runtime.MaxImageDimension())) [[unlikely]]
    {
        LOG_ERROR(HW_GPU, "Image of {}x{} is larger than the host allows", info.size.width,
                  info.size.height);
        return NULL_IMAGE_VIEW_ID;
    }
    const uint32_t layer_offset = config.BaseLayer() * info.layer_stride;
    const GPUVAddr image_gpu_addr = config.Address() - layer_offset;
    ImageId image_id = FindOrInsertImage(info, image_gpu_addr);
    if (image_id && slot_images[image_id].tiles && info.type != slot_images[image_id].info.type)
        [[unlikely]]
    {
        // Not every host can read a slice of a 3D image with tiles as a 2D one
        SaveContents(slot_images[image_id]);
        images_without_tiles.insert(slot_images[image_id].gpu_addr);
        if (True(slot_images[image_id].flags & ImageFlagBits::Tracked))
        {
            UntrackImage(slot_images[image_id], image_id);
        }
        UnregisterImage(image_id);
        DeleteImage(image_id);
        image_id = FindOrInsertImage(info, image_gpu_addr);
    }
    if (!image_id)
    {
        return NULL_IMAGE_VIEW_ID;
    }
    ImageBase & image = slot_images[image_id];
    const std::optional<SubresourceBase> found_base = image.TryFindBase(config.Address());
    if (!found_base) {
        LOG_WARNING(HW_GPU, "No subresource of the image at {:#x} starts at {:#x}", image.gpu_addr,
                    config.Address());
        return NULL_IMAGE_VIEW_ID;
    }
    const SubresourceBase base = *found_base;
    ASSERT(base.level == 0);
    const ImageViewInfo view_info(config, base.layer);
    const ImageViewId image_view_id = FindOrEmplaceImageView(image_id, view_info);
    ImageViewBase & image_view = slot_image_views[image_view_id];
    image_view.flags |= ImageViewFlagBits::Strong;
    image.flags |= ImageFlagBits::Strong;
    return image_view_id;
}

template <class P>
ImageId TextureCache<P>::FindOrInsertImage(const ImageInfo & info, GPUVAddr gpu_addr,
                                           RelaxedOptions options, bool discard_contents)
{
    if (const ImageId image_id = FindImage(info, gpu_addr, options); image_id)
    {
        return image_id;
    }
    return InsertImage(info, gpu_addr, options, discard_contents);
}

template <class P>
ImageId TextureCache<P>::FindImage(const ImageInfo & info, GPUVAddr gpu_addr,
                                   RelaxedOptions options)
{
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr)
    {
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, CalculateGuestSizeInBytes(info));
        if (!cpu_addr)
        {
            return ImageId{};
        }
    }
    const bool broken_views =
        runtime.HasBrokenTextureViewFormats() || True(options & RelaxedOptions::ForceBrokenViews);
    const bool native_bgr = runtime.HasNativeBgr();
    const bool take_first = False(options & (RelaxedOptions::Format | RelaxedOptions::Newest));
    ImageId image_id{};
    boost::container::small_vector<ImageId, 8> image_ids;
    const auto lambda = [&](ImageId existing_image_id, ImageBase & existing_image) {
        if (True(existing_image.flags & ImageFlagBits::Remapped))
        {
            return false;
        }
        if (info.type == ImageType::Linear || existing_image.info.type == ImageType::Linear)
            [[unlikely]]
        {
            const bool strict_size = False(options & RelaxedOptions::Size) &&
                                     True(existing_image.flags & ImageFlagBits::Strong);
            const ImageInfo & existing = existing_image.info;
            if (existing_image.gpu_addr == gpu_addr && existing.type == info.type &&
                existing.pitch == info.pitch &&
                IsPitchLinearSameSize(existing, info, strict_size) &&
                IsViewCompatible(existing.format, info.format, broken_views, native_bgr))
            {
                image_id = existing_image_id;
                image_ids.push_back(existing_image_id);
                return take_first && existing.format == info.format;
            }
        }
        else if (IsSubresource(info, existing_image, gpu_addr, options, broken_views,
                               native_bgr))
        {
            image_id = existing_image_id;
            image_ids.push_back(existing_image_id);
            return take_first && existing_image.info.format == info.format;
        }
        return false;
    };
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info), lambda);
    if (image_ids.size() <= 1) [[likely]]
    {
        return image_id;
    }
    return NewestImage(image_ids);
}

template <class P>
ImageId TextureCache<P>::NewestImage(std::span<const ImageId> image_ids) const
{
    return *std::ranges::max_element(image_ids, {}, [this](ImageId id) {
        return slot_images[id].modification_tick;
    });
}

template <class P>
bool TextureCache<P>::ImageCanRescale(ImageBase & image)
{
    if (!image.info.rescaleable)
    {
        return false;
    }
    if (videoSettings.resolution_info.downscale && !image.info.downscaleable)
    {
        return false;
    }
    if (!ScaledLevelsMatch(image.info, videoSettings.resolution_info))
    {
        return false;
    }
    if (True(image.flags & (ImageFlagBits::Rescaled | ImageFlagBits::CheckingRescalable)))
    {
        return true;
    }
    if (True(image.flags & ImageFlagBits::IsRescalable))
    {
        return true;
    }
    image.flags |= ImageFlagBits::CheckingRescalable;
    for (const AliasedImage & alias : image.aliased_images)
    {
        Image & other_image = slot_images[alias.id];
        if (!ImageCanRescale(other_image))
        {
            image.flags &= ~ImageFlagBits::CheckingRescalable;
            return false;
        }
    }
    image.flags &= ~ImageFlagBits::CheckingRescalable;
    image.flags |= ImageFlagBits::IsRescalable;
    return true;
}

template <class P>
void TextureCache<P>::InvalidateScale(Image & image)
{
    InvalidateAliasPublications(image);
    view_binding_signal.Raise();
    if (image.scale_tick <= frame_tick)
    {
        image.scale_tick = frame_tick + 1;
    }
    const std::span<const ImageViewId> image_view_ids = image.image_view_ids;
    VideoCommon::IR::DirtyState::Flags & dirty = graphics->dirty.flags;
    dirty[Dirty::RenderTargets] = true;
    dirty[Dirty::ZetaBuffer] = true;
    for (size_t rt = 0; rt < NUM_RT; ++rt)
    {
        dirty[Dirty::ColorBuffer0 + rt] = true;
    }
    for (const ImageViewId image_view_id : image_view_ids)
    {
        std::ranges::replace(render_targets.color_buffer_ids, image_view_id, ImageViewId{});
        if (render_targets.depth_buffer_id == image_view_id)
        {
            render_targets.depth_buffer_id = ImageViewId{};
        }
    }
    RemoveImageViewReferences(image_view_ids);
    RemoveFramebuffers(image_view_ids);
    for (const ImageViewId image_view_id : image_view_ids)
    {
        sentenced_image_view.Push(std::move(slot_image_views[image_view_id]));
        ReleaseBindlessSlot(image_view_id);
        slot_image_views.erase(image_view_id);
    }
    image.image_view_ids.clear();
    image.image_view_infos.Clear();
    InvalidateImageTables();
    has_deleted_images = true;
}

template <class P>
void TextureCache<P>::InvalidateImageTables()
{
    ++image_view_epoch;
    view_binding_signal.Raise();
    for (size_t c : active_channel_ids)
    {
        TextureCacheChannelInfo & channel_info = channel_storage[c];
        if constexpr (ENABLE_VALIDATION)
        {
            std::ranges::fill(channel_info.graphics_image_view_ids, CORRUPT_ID);
            std::ranges::fill(channel_info.compute_image_view_ids, CORRUPT_ID);
        }
        channel_info.graphics_image_table.Invalidate();
        channel_info.compute_image_table.Invalidate();
    }
}

template <class P>
uint64_t TextureCache<P>::GetScaledImageSizeBytes(const ImageBase & image)
{
    const uint64_t scale_up = static_cast<uint64_t>(videoSettings.resolution_info.up_scale *
                                          videoSettings.resolution_info.up_scale);
    const uint64_t down_shift = static_cast<uint64_t>(videoSettings.resolution_info.down_shift +
                                            videoSettings.resolution_info.down_shift);
    const uint64_t image_size_bytes =
        static_cast<uint64_t>(std::max(image.guest_size_bytes, image.unswizzled_size_bytes));
    const uint64_t tentative_size = (image_size_bytes * scale_up) >> down_shift;
    const uint64_t fitted_size = Common::AlignUp(tentative_size, 1024);
    return fitted_size;
}

template <class P>
void TextureCache<P>::QueueAsyncDecode(Image & image, ImageId image_id)
{
    UNIMPLEMENTED_IF(False(image.flags & ImageFlagBits::Converted));
    LOG_DEBUG(HW_GPU, "Queuing async texture decode");

    image.flags |= ImageFlagBits::IsDecoding;
    std::shared_ptr<AsyncDecodeContext> decode = std::make_shared<AsyncDecodeContext>();
    decode->image_id = image_id;
    async_decodes.push_back(decode);

    static Common::ScratchBuffer<uint8_t> local_unswizzle_data_buffer;
    local_unswizzle_data_buffer.resize_destructive(image.unswizzled_size_bytes);
    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> swizzle_data(*gpu_memory, image.gpu_addr, image.guest_size_bytes, &swizzle_data_buffer);

    boost::container::small_vector<BufferImageCopy, 16> copies = UnswizzleImage(*gpu_memory, image.gpu_addr, image.info, swizzle_data,
                                 local_unswizzle_data_buffer);
    const size_t out_size = MapSizeBytes(image);

    // The worker owns a reference: the cache may drop the context while it runs.
    auto func = [out_size, copies = std::move(copies), info = image.info,
                 input = std::move(local_unswizzle_data_buffer),
                 async_decode = std::move(decode)]() mutable {
        if (!async_decode->cancelled.load(std::memory_order_relaxed))
        {
            async_decode->decoded_data.resize_destructive(out_size);
            std::span copies_span{copies.data(), copies.size()};
            ConvertImage(input, info, async_decode->decoded_data, copies_span);
            async_decode->copies = std::move(copies);
        }
        async_decode->complete.store(true, std::memory_order_release);
    };
    texture_decode_worker.QueueWork(std::move(func));
}

template <class P>
void TextureCache<P>::CancelAsyncDecode(ImageId image_id)
{
    for (const std::shared_ptr<AsyncDecodeContext> & decode : async_decodes)
    {
        if (decode->image_id == image_id)
        {
            decode->cancelled.store(true, std::memory_order_relaxed);
        }
    }
}

template <class P>
void TextureCache<P>::TickAsyncDecode()
{
    const FrameLog::Part frame_part{FrameTime::Textures};
    bool has_uploads{};
    std::vector<std::shared_ptr<AsyncDecodeContext>>::iterator i = async_decodes.begin();
    for (; i != async_decodes.end(); ++i)
    {
        const std::shared_ptr<AsyncDecodeContext> & async_decode = *i;
        // The single worker completes decodes in queue order. Stopping at the first pending
        // one keeps an older result of an image from landing after a newer one.
        if (!async_decode->complete.load(std::memory_order_acquire))
        {
            break;
        }
        if (async_decode->cancelled.load(std::memory_order_relaxed))
        {
            // The image is gone and its slot may hold another one.
            continue;
        }
        Image & image = slot_images[async_decode->image_id];
        AsyncBuffer staging = runtime.UploadStagingBuffer(MapSizeBytes(image));
        ASSERT(staging.mapped_span.size() >= async_decode->decoded_data.size());
        std::memcpy(staging.mapped_span.data(), async_decode->decoded_data.data(),
                    async_decode->decoded_data.size());
        image.UploadMemory(staging, async_decode->copies);
        MarkHostContents(image);
        image.flags &= ~ImageFlagBits::IsDecoding;
        has_uploads = true;
    }
    async_decodes.erase(async_decodes.begin(), i);
    if (has_uploads)
    {
        runtime.InsertUploadMemoryBarrier();
    }
}

template <class P>
bool TextureCache<P>::ScaleUp(Image & image)
{
    const bool has_copy = image.HasScaled();
    const bool rescaled = image.ScaleUp();
    if (!rescaled)
    {
        return false;
    }
    MarkHostContents(image);
    if (!has_copy)
    {
        const uint64_t scaled_bytes = GetScaledImageSizeBytes(image);
        tracked_texture_bytes += scaled_bytes;
        total_used_memory += scaled_bytes;
    }
    InvalidateScale(image);
    return true;
}

template <class P>
bool TextureCache<P>::ScaleDown(Image & image)
{
    const bool rescaled = image.ScaleDown();
    if (!rescaled)
    {
        return false;
    }
    MarkHostContents(image);
    InvalidateScale(image);
    ResyncMissingLevels(image);
    return true;
}

template <class P>
void TextureCache<P>::KeepNativeIfLevelIsMissing(ImageId image_id, int32_t level) {
    Image& image = slot_images[image_id];
    const Settings::ResolutionScalingInfo& resolution = videoSettings.resolution_info;
    if (level < ScaledImageInfo(image.info, resolution).resources.levels) {
        return;
    }
    if (image.info.rescaleable) {
        image.info.rescaleable = false;
        // ImageCanRescale caches its answer on every image of the alias graph
        boost::container::small_vector<ImageId, 8> alias_graph{image_id};
        for (size_t index = 0; index < alias_graph.size(); ++index) {
            ImageBase& member = slot_images[alias_graph[index]];
            member.flags &= ~ImageFlagBits::IsRescalable;
            for (const AliasedImage& alias : member.aliased_images) {
                if (std::ranges::find(alias_graph, alias.id) == alias_graph.end()) {
                    alias_graph.push_back(alias.id);
                }
            }
        }
    }
    // A rescaled alias can scale this image up again, since ScaleUp doesn't ask ImageCanRescale
    if (ScaleDown(image)) {
        has_deleted_images = true;
    }
}

template <class P>
void TextureCache<P>::ResyncMissingLevels(const Image& image) {
    const int32_t scaled_levels =
        ScaledImageInfo(image.info, videoSettings.resolution_info).resources.levels;
    if (scaled_levels == image.info.resources.levels) {
        return;
    }
    const auto is_missing_level = [scaled_levels](const ImageCopy& copy) {
        return copy.dst_subresource.base_level >= scaled_levels;
    };
    boost::container::small_vector<ImageBase*, 4> sources;
    for (const AliasedImage& alias : image.aliased_images) {
        if (std::ranges::all_of(alias.copies, is_missing_level)) {
            sources.push_back(&slot_images[alias.id]);
        }
    }
    // Copies from these aliases were skipped while the image was scaled. Marking them newer
    // copies them in at the next synchronization, in the order they were written.
    std::ranges::sort(sources, {}, &ImageBase::modification_tick);
    for (ImageBase* const source : sources) {
        SetImageModificationTick(*source, ++modification_tick);
    }
}

template <class P>
ImageId TextureCache<P>::InsertImage(const ImageInfo & info, GPUVAddr gpu_addr,
                                     RelaxedOptions options, bool discard_contents)
{
    const FrameLog::Part frame_part{FrameTime::Textures};
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr)
    {
        const uint32_t size = CalculateGuestSizeInBytes(info);
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, size);
        if (!cpu_addr)
        {
            const DAddr fake_addr = ~(1ULL << 40ULL) + virtual_invalid_space;
            virtual_invalid_space += Common::AlignUp(size, 32);
            cpu_addr = std::optional<DAddr>(fake_addr);
        }
    }
    ASSERT_MSG(cpu_addr, "Tried to insert an image to an invalid gpu_addr=0x{:x}", gpu_addr);
    const ImageId image_id = JoinImages(info, gpu_addr, *cpu_addr, discard_contents);
    const Image & image = slot_images[image_id];
    // Using "image.gpu_addr" instead of "gpu_addr" is important because it might be different
    const auto [it, is_new] = image_allocs_table.try_emplace(image.gpu_addr);
    if (is_new)
    {
        it->second = slot_image_allocs.insert();
    }
    slot_image_allocs[it->second].images.push_back(image_id);
    return image_id;
}

template <class P>
ImageId TextureCache<P>::JoinImages(const ImageInfo & info, GPUVAddr gpu_addr, DAddr cpu_addr,
                                    bool discard_contents)
{
    const GPUVAddr requested_address = gpu_addr;
    ImageInfo new_info = info;
    const size_t size_bytes = CalculateGuestSizeInBytes(new_info);
    const bool broken_views = runtime.HasBrokenTextureViewFormats();
    const bool native_bgr = runtime.HasNativeBgr();
    join_overlap_ids.clear();
    join_overlaps_found.clear();
    join_left_aliased_ids.clear();
    join_right_aliased_ids.clear();
    join_ignore_textures.clear();
    join_bad_overlap_ids.clear();
    join_copies_to_do.clear();
    join_alias_indices.clear();
    const bool this_is_linear = info.type == ImageType::Linear;
    const bool merges_rows = HostRowScale(info, runtime.MaxImageDimension()) > 1;
    const auto region_check = [&](ImageId overlap_id, ImageBase & overlap) {
        if (True(overlap.flags & ImageFlagBits::Remapped))
        {
            join_ignore_textures.insert(overlap_id);
            return;
        }
        // Found through its memory: region_check_gpu must not delete it, whatever is decided here.
        // Several parts of a sparse image can find it.
        if (!join_overlaps_found.insert(overlap_id).second)
        {
            return;
        }
        const bool overlap_is_linear = overlap.info.type == ImageType::Linear;
        if (this_is_linear != overlap_is_linear)
        {
            return;
        }
        if (this_is_linear && overlap_is_linear)
        {
            // The rows of an image that merges them match those of no other
            if (info.pitch == overlap.info.pitch && gpu_addr == overlap.gpu_addr && !merges_rows &&
                False(overlap.flags & ImageFlagBits::MergedRows))
            {
                // Alias linear images with the same pitch
                join_left_aliased_ids.push_back(overlap_id);
            }
            return;
        }
        static constexpr bool strict_size = true;
        const std::optional<OverlapResult> solution = ResolveOverlap(
            new_info, gpu_addr, cpu_addr, overlap, strict_size, broken_views, native_bgr);
        if (solution)
        {
            gpu_addr = solution->gpu_addr;
            cpu_addr = solution->cpu_addr;
            new_info.resources = solution->resources;
            if (new_info.layer_stride == 0 && new_info.resources.layers > 1)
            {
                // A joined array keeps the overlap's layer layout
                new_info.layer_stride = overlap.info.layer_stride;
                new_info.maybe_unaligned_layer_stride = overlap.info.maybe_unaligned_layer_stride;
            }
            if constexpr (requires { runtime.LimitsViewFormats(); })
            {
                new_info.all_view_formats |= overlap.info.all_view_formats ||
                                             !runtime.CanView(new_info, overlap.info.format);
            }
            join_overlap_ids.push_back(overlap_id);
            join_copies_to_do.emplace_back(JoinCopy{false, overlap_id});
            return;
        }
        static constexpr RelaxedOptions options = RelaxedOptions::Size | RelaxedOptions::Format;
        const ImageBase new_image_base(new_info, gpu_addr, cpu_addr);
        if (IsSubresource(new_info, overlap, gpu_addr, options, broken_views, native_bgr))
        {
            join_left_aliased_ids.push_back(overlap_id);
            overlap.flags |= ImageFlagBits::Alias;
            join_copies_to_do.emplace_back(JoinCopy{true, overlap_id});
        }
        else if (IsSubresource(overlap.info, new_image_base, overlap.gpu_addr, options,
                               broken_views, native_bgr))
        {
            join_right_aliased_ids.push_back(overlap_id);
            overlap.flags |= ImageFlagBits::Alias;
            join_copies_to_do.emplace_back(JoinCopy{true, overlap_id});
        }
        else
        {
            join_bad_overlap_ids.push_back(overlap_id);
        }
    };
    ForEachMappedRange(*gpu_memory, gpu_addr, cpu_addr, size_bytes,
                       [&](DAddr addr, size_t size) { ForEachImageInRegion(addr, size, region_check); });
    const auto region_check_gpu = [&](ImageId overlap_id, ImageBase & overlap) {
        if (!join_overlaps_found.contains(overlap_id))
        {
            if (True(overlap.flags & ImageFlagBits::Remapped))
            {
                join_ignore_textures.insert(overlap_id);
            }
            if (overlap.gpu_addr == gpu_addr && overlap.guest_size_bytes == size_bytes)
            {
                join_ignore_textures.insert(overlap_id);
            }
        }
    };
    ForEachSparseImageInRegion(channel_state->gpu_memory.GetID(), gpu_addr, size_bytes,
                               region_check_gpu);

    const Settings::ResolutionScalingInfo& resolution = videoSettings.resolution_info;
    const auto loses_levels = [&resolution](const ImageInfo& image_info) {
        return ScaledImageInfo(image_info, resolution).resources.levels <
               image_info.resources.levels;
    };
    bool can_rescale = info.rescaleable && ScaledLevelsMatch(new_info, resolution);
    bool any_rescaled = false;
    for (const JoinCopy & copy : join_copies_to_do)
    {
        if (!can_rescale)
        {
            break;
        }
        Image & sibling = slot_images[copy.id];
        can_rescale &= ImageCanRescale(sibling);
        // A merged overlap is deleted, so a level missing on either side would lose its data
        if (!copy.is_alias) {
            can_rescale &= !loses_levels(new_info) && !loses_levels(sibling.info);
        }
        any_rescaled |= True(sibling.flags & ImageFlagBits::Rescaled);
    }

    can_rescale &= any_rescaled;

    if (can_rescale)
    {
        for (const JoinCopy & copy : join_copies_to_do)
        {
            Image & sibling = slot_images[copy.id];
            ScaleUp(sibling);
        }
    }
    else
    {
        for (const JoinCopy & copy : join_copies_to_do)
        {
            Image & sibling = slot_images[copy.id];
            ScaleDown(sibling);
        }
    }

    // Buffers of the game mapped side by side are not next to each other in device memory: without
    // the flag, the image would be registered and tracked over memory that is not its own.
    // An image without any memory keeps its made-up address: it has no part to track.
    const size_t new_size_bytes = CalculateGuestSizeInBytes(new_info);
    const bool is_sparse = !gpu_memory->IsContinuousRange(gpu_addr, new_size_bytes) &&
                           gpu_memory->GpuToCpuAddress(gpu_addr, new_size_bytes);
    const bool with_tiles = is_sparse && !merges_rows && WantsTiles(new_info, gpu_addr);
    const ImageId new_image_id =
        slot_images.insert(runtime, new_info, gpu_addr, cpu_addr, with_tiles);
    Image & new_image = slot_images[new_image_id];
    if (merges_rows)
    {
        new_image.flags |= ImageFlagBits::MergedRows;
    }
    if (is_sparse)
    {
        new_image.flags |= ImageFlagBits::Sparse;
    }

    for (const ImageId overlap_id : join_ignore_textures)
    {
        Image & overlap = slot_images[overlap_id];
        if (!discard_contents)
        {
            SaveContents(overlap);
        }
        if (True(overlap.flags & ImageFlagBits::Tracked))
        {
            UntrackImage(overlap, overlap_id);
        }
        UnregisterImage(overlap_id);
        DeleteImage(overlap_id);
    }

    std::ranges::sort(join_copies_to_do, [this](const JoinCopy & lhs, const JoinCopy & rhs) {
        const ImageBase & lhs_image = slot_images[lhs.id];
        const ImageBase & rhs_image = slot_images[rhs.id];
        return lhs_image.modification_tick < rhs_image.modification_tick;
    });

    ImageBase & new_image_base = new_image;
    for (const ImageId aliased_id : join_right_aliased_ids)
    {
        ImageBase & aliased = slot_images[aliased_id];
        size_t alias_index = new_image_base.aliased_images.size();
        if (!AddImageAlias(new_image_base, aliased, new_image_id, aliased_id))
        {
            continue;
        }
        LogDirtyAlias(aliased_id);
        ScaleLowerMipWithChain(new_image_base, aliased);
        join_alias_indices.emplace(aliased_id, alias_index);
        new_image.flags |= ImageFlagBits::Alias;
    }
    for (const ImageId aliased_id : join_left_aliased_ids)
    {
        ImageBase & aliased = slot_images[aliased_id];
        size_t alias_index = new_image_base.aliased_images.size();
        if (!AddImageAlias(aliased, new_image_base, aliased_id, new_image_id))
        {
            continue;
        }
        LogDirtyAlias(aliased_id);
        ScaleLowerMipWithChain(aliased, new_image_base);
        join_alias_indices.emplace(aliased_id, alias_index);
        new_image.flags |= ImageFlagBits::Alias;
    }
    if (True(new_image.flags & ImageFlagBits::Alias))
    {
        ++alias_dirty_epoch;
    }
    for (const ImageId aliased_id : join_bad_overlap_ids)
    {
        LinkOverlap(new_image_id, aliased_id);
    }

    ImageCopyCoverage coverage{new_info};
    // When this join cannot be rescaled, its sources have already been brought
    // back to native size above, even if resolution scaling is enabled globally.
    const bool allow_upload_elision =
        !can_rescale && new_info.type == ImageType::e2D && new_info.num_samples == 1 &&
        DefaultBlockWidth(new_info.format) == 1 && DefaultBlockHeight(new_info.format) == 1 &&
        False(new_image.flags & (ImageFlagBits::Converted | ImageFlagBits::AsynchronousDecode));
    if (allow_upload_elision)
    {
        for (const JoinCopy & copy_object : join_copies_to_do)
        {
            const Image & overlap = slot_images[copy_object.id];
            if (overlap.info.num_samples != 1 || overlap.info.format != new_info.format ||
                !overlap.IsSafeDownload())
            {
                continue;
            }
            if (copy_object.is_alias)
            {
                const std::unordered_map<ImageId, size_t>::iterator alias = join_alias_indices.find(copy_object.id);
                if (alias != join_alias_indices.end())
                {
                    coverage.Add(overlap.info, new_image.aliased_images[alias->second].copies);
                }
            }
            else
            {
                const std::optional<SubresourceBase> base = new_image.TryFindBase(overlap.gpu_addr);
                if (base)
                {
                    coverage.Add(overlap.info,
                                 MakeShrinkImageCopies(new_info, overlap.info, *base, 1, 0));
                }
            }
        }
    }
    const bool discard_for_clear =
        discard_contents && ClearCoversJoinedImage(info, new_info, requested_address, gpu_addr) &&
        False(new_image.flags & (ImageFlagBits::Converted | ImageFlagBits::AsynchronousDecode));
    if (discard_for_clear || (allow_upload_elision && coverage.Complete()))
    {
        // Every subresource will be replaced by the imminent full clear or by
        // the GPU copies below. Preserve layout transitions and memory tracking.
        new_image.flags &= ~ImageFlagBits::CpuModified;
        new_image.flags |= ImageFlagBits::GpuModified;
        UpdateNativeReadTracking(new_image, new_image_id);
        TrackImage(new_image, new_image_id);
        ClearDirtySpans(new_image);
        runtime.TransitionImageLayout(new_image);
    }
    else
    {
        RefreshContents(new_image, new_image_id);
    }
    if (can_rescale)
    {
        ScaleUp(new_image);
    }
    else
    {
        ScaleDown(new_image);
    }

    for (const JoinCopy & copy_object : join_copies_to_do)
    {
        Image & overlap = slot_images[copy_object.id];
        if (copy_object.is_alias)
        {
            if (!overlap.IsSafeDownload())
            {
                continue;
            }
            const std::unordered_map<ImageId, size_t>::iterator alias_pointer = join_alias_indices.find(copy_object.id);
            if (alias_pointer == join_alias_indices.end())
            {
                continue;
            }
            const AliasedImage & aliased = new_image.aliased_images[alias_pointer->second];
            CopyImage(new_image_id, aliased.id, aliased.copies);
            SetImageModificationTick(new_image, overlap.modification_tick);
            new_image.gpu_write_tick = std::max(new_image.gpu_write_tick, overlap.gpu_write_tick);
            continue;
        }
        if (True(overlap.flags & ImageFlagBits::GpuModified))
        {
            new_image.flags |= ImageFlagBits::GpuModified;
            UpdateNativeReadTracking(new_image, new_image_id);
            const Settings::ResolutionScalingInfo & resolution = videoSettings.resolution_info;
            const SubresourceBase base = new_image.TryFindBase(overlap.gpu_addr).value();
            const uint32_t up_scale = can_rescale ? resolution.up_scale : 1;
            const uint32_t down_shift = can_rescale ? resolution.down_shift : 0;
            boost::container::small_vector<ImageCopy, 16> copies = MakeShrinkImageCopies(new_info, overlap.info, base, up_scale, down_shift);
            if (overlap.info.num_samples != new_image.info.num_samples)
            {
                runtime.CopyImageMSAA(new_image, overlap, std::move(copies));
            }
            else
            {
                runtime.CopyImage(new_image, overlap, std::move(copies));
            }
            SetImageModificationTick(new_image, overlap.modification_tick);
            new_image.gpu_write_tick = std::max(new_image.gpu_write_tick, overlap.gpu_write_tick);
            // Deleting the overlap drops its own copy.
            AwaitReadback(new_image, new_image_id);
        }
        if (True(overlap.flags & ImageFlagBits::Tracked))
        {
            UntrackImage(overlap, copy_object.id);
        }
        UnregisterImage(copy_object.id);
        DeleteImage(copy_object.id);
    }
    // Even without contents, this submission gives it its first layout
    MarkHostContents(new_image);

    RegisterImage(new_image_id);
    return new_image_id;
}

template <class P>
std::optional<typename TextureCache<P>::BlitImages> TextureCache<P>::GetBlitImages(
    const VideoCommon::IR::BlitSurface & dst, const VideoCommon::IR::BlitSurface & src,
    const VideoCommon::IR::BlitConfig & copy)
{

    // The memory can hold an older image from another use: a blit gives no layer stride to tell them apart
    static constexpr RelaxedOptions FIND_OPTIONS = RelaxedOptions::Samples | RelaxedOptions::Newest;
    const GPUVAddr dst_addr = dst.address;
    const GPUVAddr src_addr = src.address;
    ImageInfo dst_info(dst);
    ImageInfo src_info(src);
    const uint32_t max_dimension = runtime.MaxImageDimension();
    if (!KeepsGuestRows(dst_info, max_dimension) || !KeepsGuestRows(src_info, max_dimension))
        [[unlikely]]
    {
        // The blit is done in guest memory instead
        return std::nullopt;
    }
    const bool can_be_depth_blit =
        dst_info.format == src_info.format && copy.filter == IR::BlitFilter::Point;
    ImageId dst_id;
    ImageId src_id;
    RelaxedOptions try_options = FIND_OPTIONS;
    if (can_be_depth_blit)
    {
        try_options |= RelaxedOptions::Format;
    }
    do
    {
        has_deleted_images = false;
        src_id = FindImage(src_info, src_addr, try_options);
        dst_id = FindImage(dst_info, dst_addr, try_options);
        if (!copy.must_accelerate)
        {
            do
            {
                if (!src_id && !dst_id)
                {
                    return std::nullopt;
                }
                if (src_id && True(slot_images[src_id].flags & ImageFlagBits::GpuModified))
                {
                    break;
                }
                if (dst_id && True(slot_images[dst_id].flags & ImageFlagBits::GpuModified))
                {
                    break;
                }
                return std::nullopt;
            } while (false);
        }
        const ImageBase * const src_image = src_id ? &slot_images[src_id] : nullptr;
        if (src_image && src_image->info.num_samples > 1)
        {
            RelaxedOptions find_options{FIND_OPTIONS | RelaxedOptions::ForceBrokenViews};
            src_id = FindOrInsertImage(src_info, src_addr, find_options);
            dst_id = FindOrInsertImage(dst_info, dst_addr, find_options);
            if (has_deleted_images)
            {
                continue;
            }
            break;
        }
        if (can_be_depth_blit)
        {
            const ImageBase * const dst_image = dst_id ? &slot_images[dst_id] : nullptr;
            DeduceBlitImages(dst_info, src_info, dst_image, src_image);
            if (GetFormatType(dst_info.format) != GetFormatType(src_info.format))
            {
                continue;
            }
        }
        if (!src_id)
        {
            src_id = InsertImage(src_info, src_addr, RelaxedOptions{});
        }
        if (!dst_id)
        {
            dst_id = InsertImage(dst_info, dst_addr, RelaxedOptions{});
        }
    } while (has_deleted_images);
    const ImageBase & src_image = slot_images[src_id];
    const ImageBase & dst_image = slot_images[dst_id];
    const bool native_bgr = runtime.HasNativeBgr();
    if (GetFormatType(dst_info.format) != GetFormatType(dst_image.info.format) ||
        GetFormatType(src_info.format) != GetFormatType(src_image.info.format) ||
        !VideoCore::Surface::IsViewCompatible(dst_info.format, dst_image.info.format, false,
                                              native_bgr) ||
        !VideoCore::Surface::IsViewCompatible(src_info.format, src_image.info.format, false,
                                              native_bgr))
    {
        // Make sure the images match the expected format.
        do
        {
            has_deleted_images = false;
            src_id = FindOrInsertImage(src_info, src_addr, RelaxedOptions::Newest);
            dst_id = FindOrInsertImage(dst_info, dst_addr, RelaxedOptions::Newest);
        } while (has_deleted_images);
    }
    return {BlitImages{
        .dst_id = dst_id,
        .src_id = src_id,
        .dst_format = dst_info.format,
        .src_format = src_info.format,
    }};
}

template <class P>
ImageId TextureCache<P>::FindDMAImage(const ImageInfo & info, GPUVAddr gpu_addr)
{
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!cpu_addr)
    {
        cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr, CalculateGuestSizeInBytes(info));
        if (!cpu_addr)
        {
            return ImageId{};
        }
    }
    ImageId image_id{};
    boost::container::small_vector<ImageId, 8> image_ids;
    const auto lambda = [&](ImageId existing_image_id, ImageBase & existing_image) {
        if (True(existing_image.flags & ImageFlagBits::Remapped))
        {
            return false;
        }
        if (info.type == ImageType::Linear || existing_image.info.type == ImageType::Linear)
            [[unlikely]]
        {
            const bool strict_size = True(existing_image.flags & ImageFlagBits::Strong);
            const ImageInfo & existing = existing_image.info;
            if (existing_image.gpu_addr == gpu_addr && existing.type == info.type &&
                existing.pitch == info.pitch &&
                IsPitchLinearSameSize(existing, info, strict_size) &&
                IsViewCompatible(existing.format, info.format, false, true))
            {
                image_id = existing_image_id;
                image_ids.push_back(existing_image_id);
                return true;
            }
        }
        else if (IsSubCopy(info, existing_image, gpu_addr))
        {
            image_id = existing_image_id;
            image_ids.push_back(existing_image_id);
            return true;
        }
        return false;
    };
    ForEachImageInRegion(*cpu_addr, CalculateGuestSizeInBytes(info), lambda);
    if (image_ids.size() <= 1) [[likely]]
    {
        return image_id;
    }
    return NewestImage(image_ids);
}

template <class P>
std::pair<uint32_t, uint32_t> TextureCache<P>::PrepareDmaImage(ImageId dst_id, GPUVAddr base_addr,
                                                     bool mark_as_modified)
{
    const Image & image = slot_images[dst_id];
    const std::optional<SubresourceBase> base = image.TryFindBase(base_addr);
    PrepareImage(dst_id, mark_as_modified, false);
    const Image & new_image = slot_images[dst_id];
    lru_cache.Touch(new_image.lru_index, frame_tick);
    return std::make_pair(base->level, base->layer);
}

template <class P>
SamplerId TextureCache<P>::FindSampler(const TSCEntry & config)
{
    if (std::ranges::all_of(config.raw, [](uint64_t value) { return value == 0; }))
    {
        return NULL_SAMPLER_ID;
    }
    const auto [pair, is_new] = channel_state->samplers.try_emplace(config);
    if (is_new)
    {
        pair->second = slot_samplers.insert(runtime, SamplerInfo(config));
    }
    return pair->second;
}

template <class P>
bool TextureCache<P>::CanDiscardOnClear(const ImageInfo & info, bool is_color, size_t index,
                                        const VideoCommon::IR::ClearCommand * clear_ptr)
{
    if (clear_ptr == nullptr || clear_ptr->layer_count == 0)
    {
        return false;
    }
    const VideoCommon::IR::ClearCommand & clear = *clear_ptr;
    const VideoCommon::IR::TargetsBlock & targets = *ir_draw->targets;
    const VideoCommon::IR::ViewportsBlock::Scissor & scissor = ir_draw->viewports->scissors[0];
    bool all_aspects = false;
    if (is_color)
    {
        // The clear writes target rt_control.Map(RT): only an unmapped slot is known written.
        all_aspects = index == clear.target && clear.color_mask == 0xf &&
                      index < clear.target_count && targets.output_slots[index] == index;
    }
    else
    {
        // A partial stencil write mask keeps the other stencil bits.
        const bool full_stencil = clear.stencil_mask == 0xFF;
        switch (GetFormatType(info.format))
        {
        case SurfaceType::Depth:
            all_aspects = clear.depth;
            break;
        case SurfaceType::Stencil:
            all_aspects = full_stencil;
            break;
        case SurfaceType::DepthStencil:
            all_aspects = clear.depth && full_stencil;
            break;
        default:
            break;
        }
    }
    const bool scissor_enabled = clear.use_scissor && (ir_draw->viewports->scissor_mask & 1U);
    if (scissor_enabled && !clear.upper_left)
    {
        return false;
    }
    const FullClearCoverage coverage{
        .all_aspects = all_aspects,
        .viewport_clip = clear.viewport_clip,
        .first_layer = clear.layer,
        .layer_count = clear.layer_count,
        .area_width = targets.render_width,
        .area_height = targets.render_height,
        .scissor_enabled = scissor_enabled,
        .min_x = scissor.min_x,
        .min_y = scissor.min_y,
        .max_x = scissor.max_x,
        .max_y = scissor.max_y,
    };
    if (!IsWholeImageClear(info, coverage))
    {
        return false;
    }
    const GPUVAddr target_address = is_color ? targets.colors[index].address : targets.depth.address;
    const size_t target_size = CalculateGuestSizeInBytes(info);
    const std::optional<DAddr> target_cpu = gpu_memory->GpuToCpuAddress(target_address);
    if (!target_cpu || info.is_sparse ||
        !gpu_memory->IsContinuousRange(target_address, target_size))
    {
        return false;
    }
    // Vulkan clamps attachment clears to the common framebuffer render area.
    // A smaller sibling attachment must therefore preserve the initial contents.
    const auto covers_target = [&](const ImageInfo & sibling, GPUVAddr address) {
        if (sibling.num_samples != 1 || sibling.size.width < info.size.width ||
            sibling.size.height < info.size.height || sibling.is_sparse)
        {
            return false;
        }
        const size_t size = CalculateGuestSizeInBytes(sibling);
        const std::optional<DAddr> cpu = gpu_memory->GpuToCpuAddress(address);
        if (!cpu || !gpu_memory->IsContinuousRange(address, size))
        {
            return false;
        }
        // Another bound attachment must not consume discarded contents while
        // the framebuffer is being assembled, including through a CPU alias.
        const bool gpu_overlap =
            address < target_address + target_size && target_address < address + size;
        const bool cpu_overlap = *cpu < *target_cpu + target_size && *target_cpu < *cpu + size;
        return !gpu_overlap && !cpu_overlap;
    };
    for (size_t rt = 0; rt < targets.colors.size(); ++rt)
    {
        if (is_color && rt == index)
        {
            continue;
        }
        if (targets.colors[rt].address != 0 &&
            !covers_target(ImageInfo(targets.colors[rt], true, targets.color_samples),
                           targets.colors[rt].address))
        {
            return false;
        }
    }
    if (is_color && targets.depth.address != 0 &&
        !covers_target(ImageInfo(targets.depth, false, targets.depth_samples),
                       targets.depth.address))
    {
        return false;
    }
    return true;
}

template <class P>
ImageViewId TextureCache<P>::FindColorBuffer(size_t index, const VideoCommon::IR::ClearCommand * clear)
{
    const VideoCommon::IR::TargetsBlock & block = *ir_draw->targets;
    const VideoCommon::IR::TargetsBlock::Surface & surface = block.colors[index];
    std::optional<ImageInfo> info;
    if (surface.address != 0)
    {
        info.emplace(surface, true, block.color_samples);
    }
    if (!info)
    {
        return ImageViewId{};
    }
    // The clip alone cannot distinguish row padding from live pixels. Only reuse
    // an existing texture mip of the exact extent, never invent a smaller image.
    // A wider sampled view must retain its entire row.
    if (block.render_width < surface.width && surface.format != PixelFormat::Invalid &&
        block.HasPaddedRow(surface, BytesPerBlock(surface.format)))
    {
        ImageInfo logical = *info;
        logical.size.width = block.render_width;
        if (IsBlockLinearSizeCompatible(*info, logical, 0, 0, false) &&
            CalculateGuestSizeInBytes(*info) == CalculateGuestSizeInBytes(logical))
        {
            const ImageId mip = FindImage(logical, surface.address, RelaxedOptions{});
            if (mip && True(slot_images[mip].flags & ImageFlagBits::Strong))
            {
                const Image & image = slot_images[mip];
                const std::optional<SubresourceBase> base = image.TryFindBase(surface.address);
                const ImageId wide = FindImage(*info, surface.address, RelaxedOptions{});
                if (base && image.info.format == info->format && !image.info.is_sparse &&
                    gpu_memory->IsContinuousRange(surface.address, CalculateGuestSizeInBytes(*info)) &&
                    image.info.tile_width_spacing == info->tile_width_spacing &&
                    MipBlockSize(image.info, base->level) == MipBlockSize(*info, 0) &&
                    (!wide || (False(slot_images[wide].flags & ImageFlagBits::Strong) &&
                               slot_images[wide].write_bounds.Fits(block.render_width))))
                {
                    const SubresourceRange range{.base = *base, .extent = {1, 1}};
                    return FindOrEmplaceImageView(
                        mip, ImageViewInfo(RenderTargetImageViewType(*info), info->format, range));
                }
            }
        }
    }
    return FindRenderTargetView(*info, surface.address,
                                surface.base_layer == 0 &&
                                    CanDiscardOnClear(*info, true, index, clear),
                                surface.base_layer);
}

template <class P>
ImageViewId TextureCache<P>::FindDepthBuffer(const VideoCommon::IR::ClearCommand * clear)
{
    const VideoCommon::IR::TargetsBlock & block = *ir_draw->targets;
    const VideoCommon::IR::TargetsBlock::Surface & surface = block.depth;
    std::optional<ImageInfo> info;
    if (surface.address != 0)
    {
        info.emplace(surface, false, block.depth_samples);
    }
    if (!info)
    {
        return ImageViewId{};
    }
    return FindRenderTargetView(*info, surface.address,
                                CanDiscardOnClear(*info, false, 0, clear));
}

template <class P>
ImageViewId TextureCache<P>::FindRenderTargetView(const ImageInfo & info, GPUVAddr gpu_addr,
                                                  bool discard_contents, uint32_t base_layer)
{
    if (info.size.width == 0 || info.size.height == 0 || info.size.depth == 0 ||
        info.resources.layers == 0)
    {
        // A render target of no size (a pitch smaller than one pixel, or a game that sets 0x0
        // while it changes resolution) has nothing to draw to, and Vulkan cannot create it.
        return ImageViewId{};
    }
    if (!KeepsGuestRows(info, runtime.MaxImageDimension())) [[unlikely]]
    {
        LOG_ERROR(HW_GPU, "Render target of {}x{} is larger than the host allows", info.size.width,
                  info.size.height);
        return ImageViewId{};
    }
    ImageId image_id{};
    bool delete_state = has_deleted_images;
    do
    {
        has_deleted_images = false;
        image_id = FindOrInsertImage(info, gpu_addr, RelaxedOptions{}, discard_contents);
        delete_state |= has_deleted_images;
    } while (has_deleted_images);
    has_deleted_images = delete_state;
    if (!image_id)
    {
        // Leave the attachment absent rather than binding the null view, which has no
        // render target handle and hands vkCreateFramebuffer a null VkImageView.
        return ImageViewId{};
    }
    Image & image = slot_images[image_id];
    const ImageViewType view_type = RenderTargetImageViewType(info);
    SubresourceBase base;
    if (image.info.type == ImageType::Linear)
    {
        base = SubresourceBase{.level = 0, .layer = 0};
    }
    else
    {
        base = image.TryFindBase(gpu_addr).value();
    }
    int32_t layers = image.info.type == ImageType::e3D ? info.size.depth : info.resources.layers;
    if (image.info.type != ImageType::Linear && base_layer != 0)
    {
        // Draws go to the layers, or slices of a volume, from base_layer on. The depth of the
        // target counts them from the start of the image, so the view has the ones left.
        const int32_t image_layers = image.info.type == ImageType::e3D ? image.info.size.depth
                                                                   : image.info.resources.layers;
        if (base_layer < static_cast<uint32_t>(image_layers - base.layer))
        {
            const int32_t first = static_cast<int32_t>(base_layer);
            base.layer += first;
            layers = std::max(1, std::min(layers - first, image_layers - base.layer));
        }
    }
    const SubresourceRange range{
        .base = base,
        .extent = {.levels = 1, .layers = layers},
    };
    return FindOrEmplaceImageView(image_id, ImageViewInfo(view_type, info.format, range));
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInRegion(DAddr cpu_addr, size_t size, Func && func)
{
    if (size == 0) [[unlikely]]
    {
        return;
    }
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image &>::type;
    static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 32> images;
    boost::container::small_vector<ImageMapId, 32> maps;
    ForEachCPUPage(cpu_addr, size, [this, &images, &maps, cpu_addr, size, func](uint64_t page) {
        const TextureCacheCPUMap::iterator it = page_table.find(page);
        if (it == page_table.end())
        {
            if constexpr (BOOL_BREAK)
            {
                return false;
            }
            else
            {
                return;
            }
        }
        for (const ImageMapId map_id : it->second)
        {
            ImageMapView & map = slot_map_views[map_id];
            if (map.picked)
            {
                continue;
            }
            if (!map.Overlaps(cpu_addr, size))
            {
                continue;
            }
            map.picked = true;
            maps.push_back(map_id);
            Image & image = slot_images[map.image_id];
            if (True(image.flags & ImageFlagBits::Picked))
            {
                continue;
            }
            image.flags |= ImageFlagBits::Picked;
            images.push_back(map.image_id);
            if constexpr (BOOL_BREAK)
            {
                if (func(map.image_id, image))
                {
                    return true;
                }
            }
            else
            {
                func(map.image_id, image);
            }
        }
        if constexpr (BOOL_BREAK)
        {
            return false;
        }
    });
    for (const ImageId image_id : images)
    {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
    for (const ImageMapId map_id : maps)
    {
        slot_map_views[map_id].picked = false;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInRegionGPU(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                              Func && func)
{
    if (size == 0) [[unlikely]]
    {
        return;
    }
    if (const std::optional<size_t> storage_id = getStorageID(as_id))
    {
        ForEachImageInPageTable(gpu_page_table_storage[*storage_id * 2], gpu_addr, size, func);
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachSparseImageInRegion(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                                 Func && func)
{
    if (const std::optional<size_t> storage_id = getStorageID(as_id))
    {
        ForEachImageInPageTable(gpu_page_table_storage[*storage_id * 2 + 1], gpu_addr, size, func);
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachImageInPageTable(TextureCacheGPUMap & page_table, GPUVAddr gpu_addr,
                                              size_t size, Func & func)
{
    using FuncReturn = typename std::invoke_result<Func &, ImageId, Image &>::type;
    static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 8> images;
    ForEachGPUPage(gpu_addr, size,
                   [this, &page_table, &images, gpu_addr, size, &func](uint64_t page) {
                       const TextureCacheGPUMap::iterator it = page_table.find(page);
                       if (it == page_table.end())
                       {
                           if constexpr (BOOL_BREAK)
                           {
                               return false;
                           }
                           else
                           {
                               return;
                           }
                       }
                       for (const ImageId image_id : it->second)
                       {
                           Image & image = slot_images[image_id];
                           if (True(image.flags & ImageFlagBits::Picked))
                           {
                               continue;
                           }
                           if (!image.OverlapsGPU(gpu_addr, size))
                           {
                               continue;
                           }
                           image.flags |= ImageFlagBits::Picked;
                           images.push_back(image_id);
                           if constexpr (BOOL_BREAK)
                           {
                               if (func(image_id, image))
                               {
                                   return true;
                               }
                           }
                           else
                           {
                               func(image_id, image);
                           }
                       }
                       if constexpr (BOOL_BREAK)
                       {
                           return false;
                       }
                   });
    for (const ImageId image_id : images)
    {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
}

template <class P>
template <typename Func>
void TextureCache<P>::ForEachSparseSegment(ImageBase & image, Func && func)
{
    using FuncReturn = typename std::invoke_result<Func, GPUVAddr, DAddr, size_t>::type;
    static constexpr bool RETURNS_BOOL = std::is_same_v<FuncReturn, bool>;
    const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> segments = gpu_memory->GetSubmappedRange(image.gpu_addr, image.guest_size_bytes);
    for (const auto & [gpu_addr, size] : segments)
    {
        std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        ASSERT(cpu_addr);
        if constexpr (RETURNS_BOOL)
        {
            if (func(gpu_addr, *cpu_addr, size))
            {
                break;
            }
        }
        else
        {
            func(gpu_addr, *cpu_addr, size);
        }
    }
}

template <class P>
ImageViewId TextureCache<P>::FindOrEmplaceImageView(ImageId image_id, const ImageViewInfo & info)
{
    Image & image = slot_images[image_id];
    if (const ImageViewId image_view_id = image.FindView(info); image_view_id)
    {
        return image_view_id;
    }
    KeepNativeIfLevelIsMissing(image_id, info.range.base.level);
    if constexpr (requires { runtime.LimitsViewFormats(); })
    {
        if (!runtime.CanView(image.info, info.format))
        {
            AllowAllViewFormats(image_id);
        }
    }
    const ImageViewId image_view_id =
        slot_image_views.insert(runtime, info, image_id, image, slot_images);
    image.InsertView(info, image_view_id);
    return image_view_id;
}

template <class P>
void TextureCache<P>::AllowAllViewFormats(ImageId image_id)
{
    if constexpr (requires { runtime.LimitsViewFormats(); })
    {
        Image & image = slot_images[image_id];
        sentenced_images.Push(image.AllowAllViewFormats(), image.guest_size_bytes);
        MarkHostContents(image);
        RemoveFramebuffers(image.image_view_ids);
        for (size_t index = 0; index < image.image_view_ids.size(); ++index)
        {
            const ImageViewId view_id = image.image_view_ids[index];
            ImageView & view = slot_image_views[view_id];
            const ImageViewFlagBits view_flags = view.flags;
            sentenced_image_view.Push(std::move(view));
            ReleaseBindlessSlot(view_id);
            view = ImageView(runtime, image.image_view_infos[index], image_id, image, slot_images);
            view.flags = view_flags;
        }
        LogChangedViews(image.image_view_ids);
        view_binding_signal.Raise();
        // A lookup in progress returns a null view when the epoch changes, so it must run again
        has_deleted_images = true;
    }
}

template <class P>
void TextureCache<P>::RegisterImage(ImageId image_id)
{
    view_binding_signal.Raise();
    ++image_structure_epoch;
    ImageBase & image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    MarkUnpublishedRead(image);
    // ScaleUp counts the scaled copy itself, also before the image is registered
    const uint64_t tracked_bytes = ImageBaseBytes(image);
    tracked_texture_bytes += tracked_bytes;
    total_used_memory += tracked_bytes;
    image.lru_index = lru_cache.Insert(image_id, frame_tick);
    image.gpu_page_table_index = channel_state->gpu_page_table_index;

    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, image_id](uint64_t page) {
        (*channel_state->gpu_page_table)[page].push_back(image_id);
    });
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        device_memory.RegisterFlushCacheRegion(image.cpu_addr, image.guest_size_bytes,
                                               CacheType::TextureCache);
        ImageMapId map_id =
            slot_map_views.insert(image.gpu_addr, image.cpu_addr, image.guest_size_bytes, image_id);
        ForEachCPUPage(image.cpu_addr, image.guest_size_bytes,
                       [this, map_id](uint64_t page) { page_table[page].push_back(map_id); });
        image.map_view_id = map_id;
        return;
    }
    InsertSparseMaps(image_id, slot_images[image_id], *gpu_memory);
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes, [this, image_id](uint64_t page) {
        (*channel_state->sparse_page_table)[page].push_back(image_id);
    });
}

template <class P>
void TextureCache<P>::UnregisterImage(ImageId image_id)
{
    view_binding_signal.Raise();
    ++image_structure_epoch;
    Image & image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already registered image");
    image.flags &= ~ImageFlagBits::Registered;
    image.flags &= ~ImageFlagBits::BadOverlap;
    lru_cache.Free(image.lru_index);
    const auto & clear_page_table =
        [image_id](uint64_t page,
                   std::unordered_map<uint64_t, std::vector<ImageId>, Common::IdentityHash<uint64_t>> &
                       selected_page_table) {
            const TextureCacheGPUMap::iterator page_it = selected_page_table.find(page);
            if (page_it == selected_page_table.end())
            {
                ASSERT_MSG(false, "Unregistering unregistered page=0x{:x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageId> & image_ids = page_it->second;
            const std::vector<ImageId>::iterator vector_it = std::ranges::find(image_ids, image_id);
            if (vector_it == image_ids.end())
            {
                ASSERT_MSG(false, "Unregistering unregistered image in page=0x{:x}",
                           page << YUZU_PAGEBITS);
                return;
            }
            image_ids.erase(vector_it);
        };
    TextureCacheGPUMap & image_page_table = gpu_page_table_storage[image.gpu_page_table_index];
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes,
                   [&image_page_table, &clear_page_table](uint64_t page) {
                       clear_page_table(page, image_page_table);
                   });
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        const ImageMapId map_id = image.map_view_id;
        ForEachCPUPage(image.cpu_addr, image.guest_size_bytes, [this, map_id](uint64_t page) {
            const TextureCacheCPUMap::iterator page_it = page_table.find(page);
            if (page_it == page_table.end())
            {
                ASSERT_MSG(false, "Unregistering unregistered page=0x{:x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageMapId> & image_map_ids = page_it->second;
            const std::vector<ImageMapId>::iterator vector_it = std::ranges::find(image_map_ids, map_id);
            if (vector_it == image_map_ids.end())
            {
                ASSERT_MSG(false, "Unregistering unregistered image in page=0x{:x}",
                           page << YUZU_PAGEBITS);
                return;
            }
            image_map_ids.erase(vector_it);
        });
        slot_map_views.erase(map_id);
        RefreshUnpublishedRead(image.cpu_addr, image.guest_size_bytes);
        return;
    }
    TextureCacheGPUMap & image_sparse_page_table = gpu_page_table_storage[image.gpu_page_table_index + 1];
    ForEachGPUPage(image.gpu_addr, image.guest_size_bytes,
                   [&image_sparse_page_table, &clear_page_table](uint64_t page) {
                       clear_page_table(page, image_sparse_page_table);
                   });
    RemoveSparseMaps(image_id);
}

template <class P>
void TextureCache<P>::InsertSparseMaps(ImageId image_id, const Image & image,
                                       Tegra::MemoryManager & memory)
{
    boost::container::small_vector<ImageViewId, 16> sparse_maps;
    for (const auto & [gpu_addr, size] :
         memory.GetSubmappedRange(image.gpu_addr, image.guest_size_bytes))
    {
        const std::optional<DAddr> cpu_addr = memory.GpuToCpuAddress(gpu_addr);
        ASSERT(cpu_addr);
        device_memory.RegisterFlushCacheRegion(*cpu_addr, size, CacheType::TextureCache);
        const ImageMapId map_id = slot_map_views.insert(gpu_addr, *cpu_addr, size, image_id);
        ForEachCPUPage(*cpu_addr, size,
                       [this, map_id](uint64_t page) { page_table[page].push_back(map_id); });
        sparse_maps.push_back(map_id);
    }
    sparse_views.emplace(image_id, std::move(sparse_maps));
}

template <class P>
std::vector<std::pair<DAddr, uint64_t>> TextureCache<P>::SparseMapRanges(ImageId image_id) const
{
    const SparseViews::const_iterator it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    std::vector<std::pair<DAddr, uint64_t>> ranges;
    ranges.reserve(it->second.size());
    for (const ImageMapId map_id : it->second)
    {
        const ImageMapView & map = slot_map_views[map_id];
        ranges.emplace_back(map.cpu_addr, map.size);
    }
    return ranges;
}

template <class P>
void TextureCache<P>::RemoveSparseMaps(ImageId image_id)
{
    SparseViews::iterator it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    boost::container::small_vector<ImageViewId, 16> & sparse_maps = it->second;
    for (ImageViewId & map_view_id : sparse_maps)
    {
        const ImageMapView & map_range = slot_map_views[map_view_id];
        const DAddr cpu_addr = map_range.cpu_addr;
        const std::size_t size = map_range.size;
        ForEachCPUPage(cpu_addr, size, [this, image_id](uint64_t page) {
            const TextureCacheCPUMap::iterator page_it = page_table.find(page);
            if (page_it == page_table.end())
            {
                ASSERT_MSG(false, "Unregistering unregistered page=0x{:x}", page << YUZU_PAGEBITS);
                return;
            }
            std::vector<ImageMapId> & image_map_ids = page_it->second;
            std::vector<ImageMapId>::iterator vector_it = image_map_ids.begin();
            while (vector_it != image_map_ids.end())
            {
                ImageMapView & map = slot_map_views[*vector_it];
                if (map.image_id != image_id)
                {
                    vector_it++;
                    continue;
                }
                if (!map.picked)
                {
                    map.picked = true;
                }
                vector_it = image_map_ids.erase(vector_it);
            }
        });
        slot_map_views.erase(map_view_id);
    }
    sparse_views.erase(it);
}

template <class P>
void TextureCache<P>::NotifyNativeImageModification(ImageBase & image, ImageId image_id)
{
#if defined(__APPLE__)
    MarkUnpublishedRead(image);
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        if (image.cpu_addr < ~(1ULL << 40))
            device_memory.InvalidateNativeReadRegion(image.cpu_addr, image.guest_size_bytes);
        return;
    }
    if (True(image.flags & ImageFlagBits::Registered))
    {
        const SparseViews::iterator it = sparse_views.find(image_id);
        ASSERT(it != sparse_views.end());
        for (const ImageViewId map_view_id : it->second)
        {
            const ImageMapView & map = slot_map_views[map_view_id];
            device_memory.InvalidateNativeReadRegion(map.cpu_addr, map.size);
        }
        return;
    }
    ForEachSparseSegment(image, [this](GPUVAddr, DAddr address, size_t size) {
        device_memory.InvalidateNativeReadRegion(address, size);
    });
#endif
}

template <class P>
void TextureCache<P>::UpdateNativeReadTracking(ImageBase & image, ImageId image_id)
{
    const bool required = True(image.flags & ImageFlagBits::Tracked) &&
                          True(image.flags & ImageFlagBits::GpuModified) &&
                          False(image.flags & ImageFlagBits::CpuModified);
    const bool tracked = True(image.flags & ImageFlagBits::NativeReadTracked);
    if (required && !tracked) NotifyNativeImageModification(image, image_id);
    if (required == tracked) return;
    const int32_t delta = required ? 1 : -1;
    if (required)
        image.flags |= ImageFlagBits::NativeReadTracked;
    else
        image.flags &= ~ImageFlagBits::NativeReadTracked;
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        if (image.cpu_addr < ~(1ULL << 40))
            device_memory.UpdatePagesReadCachedCount(image.cpu_addr, image.guest_size_bytes, delta);
        return;
    }
    if (True(image.flags & ImageFlagBits::Registered))
    {
        const SparseViews::iterator it = sparse_views.find(image_id);
        ASSERT(it != sparse_views.end());
        for (const ImageViewId map_view_id : it->second)
        {
            const ImageMapView & map = slot_map_views[map_view_id];
            device_memory.UpdatePagesReadCachedCount(map.cpu_addr, map.size, delta);
        }
        return;
    }
    ForEachSparseSegment(image, [this, delta](GPUVAddr, DAddr address, size_t size) {
        device_memory.UpdatePagesReadCachedCount(address, size, delta);
    });
}

template <class P>
void TextureCache<P>::TrackImage(ImageBase & image, ImageId image_id)
{
    ASSERT(False(image.flags & ImageFlagBits::Tracked));
    image.flags |= ImageFlagBits::Tracked;
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        if (image.cpu_addr < ~(1ULL << 40))
        {
            device_memory.UpdatePagesCachedCount(image.cpu_addr, image.guest_size_bytes, 1);
        }
        UpdateNativeReadTracking(image, image_id);
        return;
    }
    if (True(image.flags & ImageFlagBits::Registered))
    {
        SparseViews::iterator it = sparse_views.find(image_id);
        ASSERT(it != sparse_views.end());
        boost::container::small_vector<ImageViewId, 16> & sparse_maps = it->second;
        for (ImageViewId & map_view_id : sparse_maps)
        {
            const ImageMapView & map = slot_map_views[map_view_id];
            const DAddr cpu_addr = map.cpu_addr;
            const std::size_t size = map.size;
            device_memory.UpdatePagesCachedCount(cpu_addr, size, 1);
        }
        UpdateNativeReadTracking(image, image_id);
        return;
    }
    ForEachSparseSegment(image,
                         [this]([[maybe_unused]] GPUVAddr gpu_addr, DAddr cpu_addr, size_t size) {
                             device_memory.UpdatePagesCachedCount(cpu_addr, size, 1);
                         });
    UpdateNativeReadTracking(image, image_id);
}

template <class P>
void TextureCache<P>::UntrackImage(ImageBase & image, ImageId image_id)
{
    ASSERT(True(image.flags & ImageFlagBits::Tracked));
    image.flags &= ~ImageFlagBits::Tracked;
    // From here the CPU writes to the image without a fault, so nothing reports what it changes
    image.dirty_spans.MarkFull();
    UpdateNativeReadTracking(image, image_id);
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        if (image.cpu_addr < ~(1ULL << 40))
        {
            device_memory.UpdatePagesCachedCount(image.cpu_addr, image.guest_size_bytes, -1);
        }
        return;
    }
    ASSERT(True(image.flags & ImageFlagBits::Registered));
    SparseViews::iterator it = sparse_views.find(image_id);
    ASSERT(it != sparse_views.end());
    boost::container::small_vector<ImageViewId, 16> & sparse_maps = it->second;
    for (ImageViewId & map_view_id : sparse_maps)
    {
        const ImageMapView & map = slot_map_views[map_view_id];
        const DAddr cpu_addr = map.cpu_addr;
        const std::size_t size = map.size;
        device_memory.UpdatePagesCachedCount(cpu_addr, size, -1);
    }
}

template <class P>
void TextureCache<P>::DeleteImage(ImageId image_id, bool immediate_delete,
                                  std::vector<ImageViewId> * deferred_views,
                                  bool defer_descriptor_invalidation)
{
    view_binding_signal.Raise();
    if (!sparse_changes.empty()) [[unlikely]]
    {
        std::erase_if(sparse_changes, [image_id](const SparseChange & change) {
            return change.image_id == image_id;
        });
    }
    // The slot can be reused right away; pending decodes must not upload into it.
    // The first finished decode clears IsDecoding, so check every pending one.
    ImageBase & image = slot_images[image_id];
    CancelAsyncDecode(image_id);
    CancelGCReadback(image_id);
    CancelPendingDownloads(image_id);
    const uint64_t tracked_bytes = ImageTrackedBytes(image);
    tracked_texture_bytes =
        tracked_texture_bytes > tracked_bytes ? tracked_texture_bytes - tracked_bytes : 0;
    total_used_memory = total_used_memory > tracked_bytes ? total_used_memory - tracked_bytes : 0;
    const GPUVAddr gpu_addr = image.gpu_addr;
    const std::unordered_map<GPUVAddr, ImageAllocId>::iterator alloc_it = image_allocs_table.find(gpu_addr);
    if (alloc_it == image_allocs_table.end())
    {
        ASSERT_MSG(false, "Trying to delete an image alloc that does not exist in address 0x{:x}",
                   gpu_addr);
        return;
    }
    const ImageAllocId alloc_id = alloc_it->second;
    std::vector<ImageId> & alloc_images = slot_image_allocs[alloc_id].images;
    const std::vector<ImageId>::iterator alloc_image_it = std::ranges::find(alloc_images, image_id);
    if (alloc_image_it == alloc_images.end())
    {
        ASSERT_MSG(false, "Trying to delete an image that does not exist");
        return;
    }
    ASSERT_MSG(False(image.flags & ImageFlagBits::Tracked), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Mark render targets as dirty
    VideoCommon::IR::DirtyState::Flags & dirty = graphics->dirty.flags;
    dirty[Dirty::RenderTargets] = true;
    dirty[Dirty::ZetaBuffer] = true;
    for (size_t rt = 0; rt < NUM_RT; ++rt)
    {
        dirty[Dirty::ColorBuffer0 + rt] = true;
    }
    const std::span<const ImageViewId> image_view_ids = image.image_view_ids;
    for (const ImageViewId image_view_id : image_view_ids)
    {
        std::ranges::replace(render_targets.color_buffer_ids, image_view_id, ImageViewId{});
        if (render_targets.depth_buffer_id == image_view_id)
        {
            render_targets.depth_buffer_id = ImageViewId{};
        }
    }
    if (deferred_views)
    {
        deferred_views->insert(deferred_views->end(), image_view_ids.begin(), image_view_ids.end());
    }
    else
    {
        RemoveImageViewReferences(image_view_ids);
        RemoveFramebuffers(image_view_ids);
    }

    for (const AliasedImage & alias : image.aliased_images)
    {
        ImageBase & other_image = slot_images[alias.id];
        other_image.alias_published = false;
        [[maybe_unused]] const size_t num_removed_aliases =
            std::erase_if(other_image.aliased_images, [image_id](const AliasedImage & other_alias) {
                return other_alias.id == image_id;
            });
        other_image.CheckAliasState();
        ASSERT_MSG(num_removed_aliases == 1, "Invalid number of removed aliases: {}",
                   num_removed_aliases);
    }
    for (const ImageId overlap_id : image.overlapping_images)
    {
        ImageBase & other_image = slot_images[overlap_id];
        [[maybe_unused]] const size_t num_removed_overlaps = std::erase_if(
            other_image.overlapping_images,
            [image_id](const ImageId other_overlap_id) { return other_overlap_id == image_id; });
        if (image.info.num_samples != 1) {
            --other_image.msaa_overlap_count;
        }
        other_image.CheckBadOverlapState();
        ASSERT_MSG(num_removed_overlaps == 1, "Invalid number of removed overlapps: {}",
                   num_removed_overlaps);
    }
    for (const ImageViewId image_view_id : image_view_ids)
    {
        if (!immediate_delete)
        {
            sentenced_image_view.Push(std::move(slot_image_views[image_view_id]));
        }
        ReleaseBindlessSlot(image_view_id, immediate_delete);
        slot_image_views.erase(image_view_id);
    }
    if (coherence_manager && coherence_manager->DependenciesEnabled()) [[unlikely]]
    {
        const ResourceLifetimeManager * const life = sentenced_images.Manager();
        const TimelinePoint retire_pt =
            (!immediate_delete && life) ? life->CaptureCurrentPoint() : TimelinePoint{};
        const TimelinePoint completed_pt = life ? life->CaptureCompletedPoint() : TimelinePoint{};
        coherence_manager->Dependencies().RecordResourceRetire(
            Coherence::ResourceDomain::Image, image.resource_uid.Get(), image.modification_tick,
            retire_pt, completed_pt);
    }
    if (!immediate_delete)
    {
        if (image.tiles)
        {
            slot_images[image_id].KeepTiles();
        }
        const uint64_t retired_bytes = slot_images[image_id].guest_size_bytes;
        sentenced_images.Push(std::move(slot_images[image_id]), retired_bytes);
    }
    slot_images.erase(image_id);

    alloc_images.erase(alloc_image_it);
    if (alloc_images.empty())
    {
        image_allocs_table.erase(alloc_it);
        slot_image_allocs.erase(alloc_id);
    }
    if (defer_descriptor_invalidation)
    {
        gc_descriptor_tables_dirty = true;
    }
    else
    {
        InvalidateImageTables();
    }
    has_deleted_images = true;
}

template <class P>
void TextureCache<P>::LogChangedViews(std::span<const ImageViewId> removed_views)
{
    ++image_view_epoch;
    static constexpr size_t MAX_LOGGED_VIEWS = 65536;
    if (removed_views_log.size() > MAX_LOGGED_VIEWS) {
        removed_views_first += removed_views_log.size();
        removed_views_log.clear();
    }
    removed_views_log.insert(removed_views_log.end(), removed_views.begin(), removed_views.end());
}

template <class P>
void TextureCache<P>::RemoveImageViewReferences(std::span<const ImageViewId> removed_views)
{
    view_binding_signal.Raise();
    if (removed_views.empty())
    {
        return;
    }
    LogChangedViews(removed_views);
    size_t total_entries = 0;
    for (size_t channel : active_channel_ids)
    {
        total_entries += channel_storage[channel].image_views.size();
    }
    // Hash lookups for every reference lose to one map walk when most descriptors disappear.
    // Keep the existing batched scan for that dense case; reverse references win on sparse GC.
    if (image_view_descriptors.HasDenseViews(removed_views) ||
        (total_entries >= 64 &&
         image_view_descriptors.CountReferences(removed_views) > total_entries / 8))
    {
        const ImageViewInvalidation invalidation{removed_views};
        for (size_t channel : active_channel_ids)
        {
            std::unordered_map<TICEntry, ImageViewId> & entries = channel_storage[channel].image_views;
            for (std::unordered_map<TICEntry, ImageViewId>::iterator it = entries.begin(); it != entries.end();)
            {
                if (invalidation.Contains(it->second))
                {
                    it = entries.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        image_view_descriptors.ForgetViews(removed_views);
        return;
    }
    image_view_descriptors.Invalidate(removed_views,
                                      [this](size_t channel, const TICEntry & descriptor, ImageViewId removed) {
                                          std::unordered_map<TICEntry, ImageViewId> & entries = channel_storage[channel].image_views;
                                          const std::unordered_map<TICEntry, ImageViewId>::iterator it = entries.find(descriptor);
                                          // Guard against a descriptor being rebound to a different image view.
                                          if (it != entries.end() && it->second == removed)
                                          {
                                              entries.erase(it);
                                          }
                                      });
}

template <class P>
void TextureCache<P>::RemoveFramebuffers(std::span<const ImageViewId> removed_views)
{
    if (removed_views.empty())
    {
        return;
    }
    for (const ImageViewId view_id : removed_views)
    {
        const std::unordered_map<ImageViewId, boost::container::small_vector<RenderTargets, 4>>::iterator map_it = view_framebuffers.find(view_id);
        if (map_it == view_framebuffers.end())
        {
            continue;
        }
        boost::container::small_vector<RenderTargets, 4> keys = std::move(map_it->second);
        view_framebuffers.erase(map_it);
        for (const RenderTargets & key : keys)
        {
            const std::unordered_map<RenderTargets, FramebufferId>::iterator fb_it = framebuffers.find(key);
            if (fb_it == framebuffers.end())
            {
                continue;
            }
            const FramebufferId framebuffer_id = fb_it->second;
            ASSERT(framebuffer_id);
            sentenced_framebuffers.Push(std::move(slot_framebuffers[framebuffer_id]));
            slot_framebuffers.erase(framebuffer_id);
            if (framebuffer_id == last_framebuffer_id)
            {
                last_framebuffer_id = FramebufferId{};
            }
            framebuffers.erase(fb_it);
            const auto unlink_view = [&](ImageViewId other_id) {
                if (!other_id || other_id == view_id)
                {
                    return;
                }
                const std::unordered_map<ImageViewId, boost::container::small_vector<RenderTargets, 4>>::iterator other_it = view_framebuffers.find(other_id);
                if (other_it == view_framebuffers.end())
                {
                    return;
                }
                boost::container::small_vector<RenderTargets, 4> & list = other_it->second;
                list.erase(std::remove(list.begin(), list.end(), key), list.end());
                if (list.empty())
                {
                    view_framebuffers.erase(other_it);
                }
            };
            unlink_view(key.depth_buffer_id);
            for (const ImageViewId color_id : key.color_buffer_ids)
            {
                unlink_view(color_id);
            }
        }
    }
}

template <class P>
void TextureCache<P>::MarkUnpublishedRead(ImageBase & image)
{
#if defined(__APPLE__)
    if (!image.info.forced_flushed || False(image.flags & ImageFlagBits::GpuModified))
    {
        return;
    }
    if (False(image.flags & ImageFlagBits::Sparse))
    {
        unpublished_read_pages.Set(image.cpu_addr, image.guest_size_bytes);
        return;
    }
    // Sparse pages are never refreshed: they stay conservatively set.
    ForEachSparseSegment(image, [this](GPUVAddr, DAddr address, size_t size) {
        unpublished_read_pages.Set(address, size);
    });
#endif
}

template <class P>
void TextureCache<P>::RefreshUnpublishedRead(DAddr addr, size_t size)
{
#if defined(__APPLE__)
    if (addr >= ~(1ULL << 40))
    {
        return;
    }
    using Bits = decltype(unpublished_read_pages);
    const DAddr end = Common::AlignUp(addr + size, Bits::PAGE_SIZE);
    for (DAddr page = Common::AlignDown(addr, Bits::PAGE_SIZE); page < end; page += Bits::PAGE_SIZE)
    {
        if (unpublished_read_pages.Any(page, Bits::PAGE_SIZE) &&
            !HasUnpublishedReadImage(page, Bits::PAGE_SIZE))
        {
            unpublished_read_pages.Clear(page, Bits::PAGE_SIZE);
        }
    }
#endif
}

template <class P>
bool TextureCache<P>::HasAliasReaders(const ImageBase& image) const
{
    if (!image.aliased_images.empty()) {
        return true;
    }
    // Other overlaps are never copied, except a 1x depth buffer into its MSAA alias.
    // Render targets are written on every draw, so a plain overlap must not reset the
    // descriptors that draws reuse.
    return image.info.num_samples == 1 && image.msaa_overlap_count != 0;
}

template <class P>
void TextureCache<P>::InvalidateAliasPublications(ImageBase& image) {
    image.alias_published = false;
    for (const AliasedImage& alias : image.aliased_images) {
        slot_images[alias.id].alias_published = false;
    }
}

template <class P>
void TextureCache<P>::SetImageModificationTick(ImageBase& image, uint64_t tick, bool is_bound_rt,
                                                const SubresourceRange* write, uint32_t width)
{
    image.write_bounds.Record(width);
    if (image.modification_tick == tick) {
        return;
    }
    if (tick < image.modification_tick) {
        image.aliases_dirty = true;
        ForgetDirtyAliases();
    }
    image.modification_tick = tick;
    bool newly_dirty_alias = false;
    image.alias_published = false;
    for (const AliasedImage& alias : image.aliased_images) {
        ImageBase& peer = slot_images[alias.id];
        if (peer.alias_published &&
            (!write || alias.copies.size() != 1 ||
             !AliasedImage::Disjoint(alias.copies.front().dst_subresource, *write))) {
            peer.alias_published = false;
        }
        if (tick > peer.modification_tick && !peer.aliases_dirty) {
            peer.aliases_dirty = true;
            newly_dirty_alias = true;
            LogDirtyAlias(alias.id);
        }
    }
    bool newly_dirty_msaa = false;
    if (image.info.num_samples == 1 && image.msaa_overlap_count != 0) {
        // Lets cached draws see that an MSAA depth alias must copy this image again
        newly_dirty_msaa = true;
        for (const ImageId id : image.overlapping_images) {
            ImageBase& peer = slot_images[id];
            if (peer.info.num_samples != 1) {
                if (tick > peer.modification_tick && !peer.aliases_dirty) {
                    peer.aliases_dirty = true;
                    LogDirtyAlias(id);
                }
            }
        }
    }
    if (newly_dirty_alias || newly_dirty_msaa) {
        view_content_signal.Raise();
        if (is_bound_rt) {
            DeferRuntimeAliases();
        } else {
            ++alias_dirty_epoch;
        }
    } else if (is_bound_rt && HasAliasReaders(image)) {
        DeferRuntimeAliases();
    }
}

template <class P>
void TextureCache<P>::MarkModification(ImageBase & image, ImageId image_id,
                                       const SubresourceRange* write, uint32_t width)
{
    if (binding_compute && coherence_manager)
    {
        coherence_manager->MarkComputeWrite(image.cpu_addr, image.guest_size_bytes);
    }
    image.flags |= ImageFlagBits::GpuModified;
    if (coherence_manager && coherence_mode != Coherence::ManagerMode::Off) [[unlikely]]
    {
        coherence_manager->OnDeviceRange(device_memory,
                                         Coherence::Manager::RangeEvent::ImageGpuWrite,
                                         image.cpu_addr, image.guest_size_bytes);
    }
    // Render targets are marked on every draw, only check them when an alias reads them
    SetImageModificationTick(image, ++modification_tick,
                             !binding_compute && HasAliasReaders(image) &&
                                 IsBoundRenderTarget(image_id), write,
                             videoSettings.resolution_info.active ? 0 : width);
    image.gpu_write_tick = modification_tick;
    if constexpr (requires { runtime.CurrentTick(); })
    {
        image.host_write_tick = runtime.CurrentTick();
        image.host_content_tick = image.host_write_tick;
    }
    NotifyNativeImageModification(image, image_id);
    UpdateNativeReadTracking(image, image_id);
    QueuePreemptiveDownload(image, image_id);
    AwaitReadback(image, image_id, write);
}

template <class P>
void TextureCache<P>::MarkHostContents(ImageBase & image)
{
    if constexpr (requires { runtime.CurrentTick(); })
    {
        image.host_content_tick = runtime.CurrentTick();
    }
}

template <class P>
void TextureCache<P>::QueuePreemptiveDownload(ImageBase & image, ImageId image_id)
{
    if (image.info.forced_flushed)
    {
        QueueDownload(image, image_id);
    }
}

template <class P>
void TextureCache<P>::QueueDownload(ImageBase & image, ImageId image_id)
{
    if (True(image.flags & (ImageFlagBits::DownloadQueued | ImageFlagBits::Remapped |
                            ImageFlagBits::MergedRows)) ||
        image.unswizzled_size_bytes == 0)
    {
        return;
    }
    image.flags |= ImageFlagBits::DownloadQueued;
    uncommitted_downloads.emplace_back(PendingDownload{0, image_id});
}

template <class P>
void TextureCache<P>::AwaitReadback(ImageBase & image, ImageId image_id, const SubresourceRange * write)
{
    if (!ReadsBackForCpu() || image.info.forced_flushed || image.info.num_samples > 1 ||
        True(image.flags & ImageFlagBits::Sparse))
    {
        return;
    }
    if (False(image.flags & ImageFlagBits::AwaitsReadback))
    {
        image.flags |= ImageFlagBits::AwaitsReadback;
        images_awaiting_readback.push_back(image_id);
        image.readback_schedule.StartDrawing(frame_tick);
    }
    const SubresourceExtent & resources = image.info.resources;
    const bool last_subresource = write == nullptr ||
                                  (write->base.level + write->extent.levels >= resources.levels &&
                                   write->base.layer + write->extent.layers >= resources.layers);
    image.readback_schedule.Draw(frame_tick, last_subresource);
}

template <class P>
void TextureCache<P>::QueueDownloadsForCpu()
{
    const auto is_overdue = [this](ImageId image_id) {
        const ReadbackSchedule & schedule = slot_images[image_id].readback_schedule;
        return schedule.IsOverdue() && !schedule.IsWaiting(frame_tick);
    };
    const std::vector<ImageId>::iterator overdue = std::ranges::find_if(images_awaiting_readback, is_overdue);
    const ImageId oldest_overdue = overdue != images_awaiting_readback.end() ? *overdue : ImageId{};
    const auto is_done = [this, oldest_overdue](ImageId image_id) {
        ImageBase & image = slot_images[image_id];
        ReadbackSchedule & schedule = image.readback_schedule;
        if (schedule.IsWaiting(frame_tick) || !schedule.FinishedDrawingAtFence(frame_tick))
        {
            return false;
        }
        const uint64_t guest_address = device_memory.GuestAddress(image.cpu_addr);
        const uint64_t read_hint = cpu_read_textures->LastReadHint(guest_address, image.guest_size_bytes);
        const bool may_be_read = read_hint != CpuReadTextures::NoReadHint && image.IsSafeDownload();
        if (may_be_read && !schedule.IsCopyDue(read_hint, frame_tick))
        {
            schedule.WaitUntilDue(frame_tick);
            return false;
        }
        // The oldest overdue one needs no room, or newer ones could hold it up for ever.
        if (may_be_read && !readback_budget.HasRoom(frame_tick) && image_id != oldest_overdue)
        {
            schedule.WaitForRoom(frame_tick);
            return false;
        }
        if (may_be_read)
        {
            schedule.NoteCopy(read_hint);
            readback_budget.Spend(frame_tick, image.guest_size_bytes);
            QueueDownload(image, image_id);
        }
        image.flags &= ~ImageFlagBits::AwaitsReadback;
        return true;
    };
    // The newest first: an image drawn once goes ahead of those the game draws all the time.
    const std::vector<ImageId>::reverse_iterator done =
        std::remove_if(images_awaiting_readback.rbegin(), images_awaiting_readback.rend(), is_done);
    images_awaiting_readback.erase(images_awaiting_readback.begin(), done.base());
}

template <class P>
bool TextureCache<P>::IsBoundRenderTarget(ImageId image_id) const
{
    const auto is_image = [&](ImageViewId view_id) {
        return view_id && slot_image_views[view_id].image_id == image_id;
    };
    return std::ranges::any_of(render_targets.color_buffer_ids, is_image) ||
           is_image(render_targets.depth_buffer_id);
}

template <class P>
void TextureCache<P>::SynchronizeAliases(ImageId image_id)
{
    Image & image = slot_images[image_id];
    if (!image.aliases_dirty) {
        DEBUG_ASSERT(std::ranges::none_of(image.aliased_images, [&](const AliasedImage& alias) {
            return slot_images[alias.id].modification_tick > image.modification_tick;
        }));
        return;
    }
    // Clear before preparing copies, as rescaling can mark an alias newer again.
    image.aliases_dirty = false;
    bool deferred_bound_rt = false;
    boost::container::small_vector<const AliasedImage *, 8> aliased_images;
    bool any_rescaled = True(image.flags & ImageFlagBits::Rescaled);
    bool any_modified = True(image.flags & ImageFlagBits::GpuModified);
    uint64_t most_recent_tick = image.modification_tick;
    for (const AliasedImage & aliased : image.aliased_images)
    {
        ImageBase & aliased_image = slot_images[aliased.id];
        if (image.modification_tick < aliased_image.modification_tick)
        {
            if (defer_bound_rt_aliases && IsBoundRenderTarget(aliased.id))
            {
                deferred_bound_rt = true;
                continue;
            }
            most_recent_tick = std::max(most_recent_tick, aliased_image.modification_tick);
            aliased_images.push_back(&aliased);
            any_rescaled |= True(aliased_image.flags & ImageFlagBits::Rescaled);
            any_modified |= True(aliased_image.flags & ImageFlagBits::GpuModified);
        }
    }
    if (deferred_bound_rt)
    {
        image.aliases_dirty = true;
        LogDirtyAlias(image_id);
        DeferRuntimeAliases();
    }
    if (aliased_images.empty())
    {
        return;
    }
    if (image.alias_published && image.aliased_images.size() == 1 &&
        !videoSettings.resolution_info.active && !any_rescaled) {
        // The sole peer is already at this tick. No bytes changed or need propagating.
        image.modification_tick = most_recent_tick;
        return;
    }
    ++alias_sync_count;
    // A table holds descriptors that no shader reads, like one per size of a target rendered at a
    // dynamic resolution. Its images are synced when it is prepared, not each time a target changes.
    if (!preparing_runtime_table && !IsBoundRenderTarget(image_id) &&
        image.last_eager_use_frame == frame_tick)
    {
        image.flags |= ImageFlagBits::EagerAliasSync;
    }
    const bool can_rescale = ImageCanRescale(image);
    if (any_rescaled)
    {
        if (can_rescale)
        {
            ScaleUp(image);
        }
        else
        {
            ScaleDown(image);
        }
    }
    // A copy into one mip or array layer leaves the other published slices intact.
    if (aliased_images.size() == 1 && aliased_images.front()->copies.size() == 1 &&
        !any_rescaled && !videoSettings.resolution_info.active) {
        const SubresourceLayers& dst = aliased_images.front()->copies.front().dst_subresource;
        const SubresourceRange range{{dst.base_level, dst.base_layer}, {1, dst.num_layers}};
        SetImageModificationTick(image, most_recent_tick, false, &range);
    } else {
        SetImageModificationTick(image, most_recent_tick);
    }
    NotifyNativeImageModification(image, image_id);
    if (any_modified)
    {
        image.flags |= ImageFlagBits::GpuModified;
        UpdateNativeReadTracking(image, image_id);
    }
    std::ranges::sort(aliased_images, [this](const AliasedImage * lhs, const AliasedImage * rhs) {
        const ImageBase & lhs_image = slot_images[lhs->id];
        const ImageBase & rhs_image = slot_images[rhs->id];
        return lhs_image.modification_tick < rhs_image.modification_tick;
    });
    // Cull older alias copies that are 100% overwritten by a strictly newer alias copy
    // in the same synchronization batch (e.g. dynamic resolution scaling ping-ponging across
    // many sizes at the same guest address). Iterating newest-to-oldest preserves exact
    // final pixel contents while avoiding O(N^2) redundant GPU blits.
    if (aliased_images.size() > 1 && image.info.resources.levels == 1)
    {
        struct CoverRect
        {
            uint32_t w;
            uint32_t h;
            uint32_t d;
            int32_t layers;
        };
        boost::container::small_vector<CoverRect, 8> later_covers;
        boost::container::small_vector<const AliasedImage *, 8> filtered;
        filtered.reserve(aliased_images.size());
        for (size_t i = aliased_images.size(); i-- > 0;)
        {
            const AliasedImage * const aliased = aliased_images[i];
            bool single_origin_copy = false;
            CoverRect rect{};
            if (aliased->copies.size() == 1)
            {
                const ImageCopy & c = aliased->copies[0];
                if (c.dst_offset.x == 0 && c.dst_offset.y == 0 && c.dst_offset.z == 0 &&
                    c.dst_subresource.base_level == 0 && c.dst_subresource.base_layer == 0)
                {
                    single_origin_copy = true;
                    rect = CoverRect{c.extent.width, c.extent.height, c.extent.depth,
                                     c.dst_subresource.num_layers};
                }
            }
            bool dominated = false;
            if (single_origin_copy)
            {
                for (const CoverRect & later : later_covers)
                {
                    if (later.w >= rect.w && later.h >= rect.h && later.d >= rect.d &&
                        later.layers >= rect.layers)
                    {
                        dominated = true;
                        break;
                    }
                }
            }
            if (dominated)
            {
                continue;
            }
            filtered.push_back(aliased);
            if (single_origin_copy)
            {
                if (rect.w >= image.info.size.width && rect.h >= image.info.size.height &&
                    rect.d >= image.info.size.depth && rect.layers >= image.info.resources.layers)
                {
                    // Covers 100% of the destination image; no earlier copy can survive.
                    break;
                }
                later_covers.push_back(rect);
            }
        }
        std::ranges::reverse(filtered);
        aliased_images = std::move(filtered);
    }
    else if (aliased_images.size() > 1 && image.info.resources.levels > 1 &&
             image.info.resources.levels <= 32)
    {
        const uint32_t full_level_mask =
            image.info.resources.levels == 32 ? ~uint32_t{0} : ((uint32_t{1} << image.info.resources.levels) - 1);
        boost::container::small_vector<const AliasedImage *, 8> filtered;
        filtered.reserve(aliased_images.size());
        for (size_t i = aliased_images.size(); i-- > 0;)
        {
            const AliasedImage * const aliased = aliased_images[i];
            filtered.push_back(aliased);
            uint32_t covered_levels = 0;
            for (const ImageCopy & c : aliased->copies)
            {
                const int32_t level = c.dst_subresource.base_level;
                if (level < 0 || level >= image.info.resources.levels ||
                    c.dst_offset.x != 0 || c.dst_offset.y != 0 || c.dst_offset.z != 0 ||
                    c.dst_subresource.base_layer != 0 ||
                    c.dst_subresource.num_layers < image.info.resources.layers)
                {
                    continue;
                }
                const uint32_t mip_w = std::max(1u, image.info.size.width >> level);
                const uint32_t mip_h = std::max(1u, image.info.size.height >> level);
                const uint32_t mip_d = std::max(1u, image.info.size.depth >> level);
                if (c.extent.width >= mip_w && c.extent.height >= mip_h && c.extent.depth >= mip_d)
                {
                    covered_levels |= uint32_t{1} << level;
                }
            }
            if (covered_levels == full_level_mask)
            {
                // Covers 100% of every mip level of the destination image.
                break;
            }
        }
        std::ranges::reverse(filtered);
        aliased_images = std::move(filtered);
    }
    // NVIDIA can drop an image-to-image copy whose source was cleared and then rendered in
    // the command buffer being recorded, even with a full barrier between them. Copy those
    // sources through a buffer instead. This never submits: render targets are synchronized
    // here in the middle of a draw, after its buffers were bound.
    // Sources that were only drawn to copy fine, so they don't pay for it.
    const auto copy_alias = [&](const AliasedImage * aliased) {
        if constexpr (requires {
                          runtime.CurrentTick();
                          runtime.NeedsAliasCopyThroughBuffer();
                          runtime.CopyImageThroughBuffer(image, image, aliased->copies);
                      })
        {
            Image & source = slot_images[aliased->id];
            const uint64_t host_tick = runtime.CurrentTick();
            if (source.host_clear_tick == host_tick && source.host_write_tick == host_tick &&
                True(source.flags & ImageFlagBits::GpuModified) &&
                runtime.NeedsAliasCopyThroughBuffer())
            {
                std::vector<ImageCopy> copies = aliased->copies;
                ScaleImageCopies(image, source, copies);
                if (copies.empty() || runtime.CopyImageThroughBuffer(image, source, copies))
                {
                    MarkHostContents(image);
                    return;
                }
            }
        }
        CopyImage(image_id, aliased->id, aliased->copies);
    };
    const Settings::ResolutionScalingInfo & resolution = videoSettings.resolution_info;
    for (const AliasedImage * const aliased : aliased_images)
    {
        if (!resolution.active || !any_rescaled)
        {
            copy_alias(aliased);
            continue;
        }
        Image & aliased_image = slot_images[aliased->id];
        if (!can_rescale)
        {
            ScaleDown(aliased_image);
            copy_alias(aliased);
            continue;
        }
        ScaleUp(aliased_image);
        copy_alias(aliased);
    }

    // Only the last writer to a mip/layer can certify a matching single-peer image.
    // Unknown formats, scaling and large alias sets keep whole-image synchronization.
    if (resolution.active || image.info.type != ImageType::e2D ||
        image.info.num_samples != 1 ||
        (image.info.resources.levels <= 1 && image.info.resources.layers <= 1) ||
        GetFormatType(image.info.format) != SurfaceType::ColorTexture ||
        aliased_images.size() > 32 || any_rescaled) {
        return;
    }
    for (size_t i = 0; i < aliased_images.size(); ++i) {
        const AliasedImage& alias = *aliased_images[i];
        ImageBase& source = slot_images[alias.id];
        if (alias.copies.size() != 1 || source.aliased_images.size() != 1 ||
            source.info.type != ImageType::e2D || source.info.num_samples != 1 ||
            source.info.resources.levels != 1 || source.info.resources.layers != 1 ||
            source.info.format != image.info.format ||
            True(source.flags & ImageFlagBits::CpuModified)) {
            continue;
        }
        const SubresourceLayers& dst = alias.copies.front().dst_subresource;
        const SubresourceRange range{{dst.base_level, dst.base_layer}, {1, dst.num_layers}};
        bool last = true;
        for (size_t j = i + 1; last && j < aliased_images.size(); ++j) {
            for (const ImageCopy& later : aliased_images[j]->copies) {
                if (!AliasedImage::Disjoint(later.dst_subresource, range)) {
                    last = false;
                    break;
                }
            }
        }
        source.alias_published = last;
    }
}

template <class P>
void TextureCache<P>::PrepareImage(ImageId image_id, bool is_modification, bool invalidate,
                                   const SubresourceRange* write, uint32_t width)
{
    Image & image = slot_images[image_id];
    if (invalidate)
    {
        image.flags &= ~ImageFlagBits::CpuModified;
        // A clear immediately writes the image again. Preserve its GPU-dirty epoch instead
        // of unprotecting and reprotecting the same pages before MarkModification below.
        if (!is_modification)
        {
            image.flags &= ~ImageFlagBits::GpuModified;
            ++gpu_modified_clears;
            UpdateNativeReadTracking(image, image_id);
        }
        if (False(image.flags & ImageFlagBits::Tracked))
        {
            TrackImage(image, image_id);
        }
        // The GPU replaces the whole image: guest memory only becomes newer with later writes
        ClearDirtySpans(image);
    }
    else
    {
        if (!is_modification)
        {
            (preparing_runtime_table ? image.last_table_use_frame : image.last_eager_use_frame) =
                frame_tick;
        }
        RefreshContents(image, image_id);
        SynchronizeAliases(image_id);
        SynchronizeMsaaDepthAliases(image_id);
    }
    if (is_modification)
    {
        MarkModification(image, image_id, invalidate ? nullptr : write, invalidate ? 0 : width);
    }
    lru_cache.Touch(image.lru_index, frame_tick);
}

template <class P>
void TextureCache<P>::SynchronizeMsaaDepthAliases(ImageId image_id) {
    // A game can map one depth buffer at two GPU addresses: once as 1x and once as MSAA.
    // The MSAA sample grid then covers the 1x pixels one to one. The two images don't fit
    // each other by GPU address, so they are kept as bad overlaps and were never synced.
    Image& image = slot_images[image_id];
    if (image.info.num_samples == 1 || image.overlapping_images.empty()) {
        return;
    }
    if constexpr (requires { runtime.CopyDepthToMSAAAlias(image, image); }) {
        const auto is_alias = [&image](const ImageBase& source) {
            const ImageInfo& dst = image.info;
            const ImageInfo& src = source.info;
            return src.num_samples == 1 && source.cpu_addr == image.cpu_addr &&
                   source.guest_size_bytes == image.guest_size_bytes &&
                   src.type == ImageType::e2D && dst.type == ImageType::e2D &&
                   src.format == dst.format &&
                   GetFormatType(dst.format) != SurfaceType::ColorTexture &&
                   src.size.width == dst.size.width && src.size.height == dst.size.height &&
                   src.size.depth == dst.size.depth && src.block == dst.block &&
                   src.tile_width_spacing == dst.tile_width_spacing &&
                   src.resources.levels == 1 && dst.resources.levels == 1 &&
                   src.resources.layers == 1 && dst.resources.layers == 1 &&
                   True(source.flags & ImageFlagBits::Rescaled) ==
                       True(image.flags & ImageFlagBits::Rescaled);
        };
        ImageId newest_id{};
        uint64_t newest_tick = image.modification_tick;
        for (const ImageId overlap_id : image.overlapping_images) {
            const Image& source = slot_images[overlap_id];
            if (source.modification_tick > newest_tick &&
                True(source.flags & ImageFlagBits::GpuModified) && is_alias(source)) {
                newest_id = overlap_id;
                newest_tick = source.modification_tick;
            }
        }
        if (!newest_id) {
            return;
        }
        Image& source = slot_images[newest_id];
        if (!runtime.CopyDepthToMSAAAlias(image, source)) {
            return;
        }
        MarkHostContents(image);
        SetImageModificationTick(image, newest_tick);
        NotifyNativeImageModification(image, image_id);
        image.flags |= ImageFlagBits::GpuModified;
        UpdateNativeReadTracking(image, image_id);
    }
}

template <class P>
void TextureCache<P>::PrepareImageView(ImageViewId image_view_id, bool is_modification,
                                       bool invalidate)
{
    if (!image_view_id)
    {
        return;
    }
    const ImageViewBase & image_view = slot_image_views[image_view_id];
    if (image_view.IsBuffer())
    {
        return;
    }
    const SubresourceRange range = image_view.range;
    PrepareImage(image_view.image_id, is_modification, invalidate, &range,
                 is_modification && ir_draw ? ir_draw->targets->WriteBoundsWidth() : 0);
}

template <class P>
void TextureCache<P>::ScaleImageCopies(const ImageBase & dst, const ImageBase & src,
                                       std::vector<ImageCopy> & copies) const
{
    if (False(src.flags & ImageFlagBits::Rescaled))
    {
        return;
    }
    ASSERT(True(dst.flags & ImageFlagBits::Rescaled));
    const bool both_2d{src.info.type == ImageType::e2D && dst.info.type == ImageType::e2D};
    const Settings::ResolutionScalingInfo & resolution = videoSettings.resolution_info;
    for (ImageCopy & copy : copies)
    {
        copy.src_offset.x = resolution.ScaleUp(copy.src_offset.x);
        copy.dst_offset.x = resolution.ScaleUp(copy.dst_offset.x);
        copy.extent.width = resolution.ScaleUp(copy.extent.width);
        if (both_2d)
        {
            copy.src_offset.y = resolution.ScaleUp(copy.src_offset.y);
            copy.dst_offset.y = resolution.ScaleUp(copy.dst_offset.y);
            copy.extent.height = resolution.ScaleUp(copy.extent.height);
        }
    }
    const int32_t src_levels = ScaledImageInfo(src.info, resolution).resources.levels;
    const int32_t dst_levels = ScaledImageInfo(dst.info, resolution).resources.levels;
    std::erase_if(copies, [&](const ImageCopy& copy) {
        return copy.src_subresource.base_level >= src_levels ||
               copy.dst_subresource.base_level >= dst_levels;
    });
}

template <class P>
void TextureCache<P>::CopyImage(ImageId dst_id, ImageId src_id, std::vector<ImageCopy> copies)
{
    Image & dst = slot_images[dst_id];
    Image & src = slot_images[src_id];
    if (True((dst.flags | src.flags) & ImageFlagBits::MergedRows)) [[unlikely]]
    {
        // Their rows do not match: such an image only gets its contents from guest memory
        return;
    }
    const bool is_rescaled = True(src.flags & ImageFlagBits::Rescaled);
    ScaleImageCopies(dst, src, copies);
    if (copies.empty()) {
        return;
    }
    if (coherence_manager && coherence_manager->DependenciesEnabled()) [[unlikely]]
    {
        Coherence::PhysicalDependencyTracker & deps = coherence_manager->Dependencies();
        const ResourceLifetimeManager * const life = sentenced_images.Manager();
        const uint64_t tick = life ? life->CaptureCurrentPoint().Get(QueueId::Graphics) : 0;
        const uint64_t map_gen = coherence_manager->MappingGeneration();
        Coherence::ScopedDependencyCommand cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::ImageCopy,
                       .tick = tick,
                       .mapping_gen = map_gen,
                   });
        for (const ImageCopy & copy : copies)
        {
            const Coherence::ImageSubresource src_sub = MakeDependencySubresource(
                src, copy.src_subresource.base_level, 1, copy.src_subresource.base_layer,
                copy.src_subresource.num_layers);
            const Coherence::ImageSubresource dst_sub = MakeDependencySubresource(
                dst, copy.dst_subresource.base_level, 1, copy.dst_subresource.base_layer,
                copy.dst_subresource.num_layers);
            RecordImageAccess(
                deps, gpu_memory, device_memory, src, Coherence::AccessIntent::Read,
                Coherence::AccessStage::Transfer,
                Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                       .id = src.resource_uid.Get(),
                                       .version = src.modification_tick,
                                       .mapping_gen = map_gen},
                src_sub);
            RecordImageAccess(
                deps, gpu_memory, device_memory, dst,
                Coherence::AccessIntent::ReadWrite, Coherence::AccessStage::Transfer,
                Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Image,
                                       .id = dst.resource_uid.Get(),
                                       .version = dst.modification_tick,
                                       .mapping_gen = map_gen},
                dst_sub, Coherence::WriteCertainty::PossiblePartial);
        }
    }
    const SurfaceType dst_format_type = GetFormatType(dst.info.format);
    const SurfaceType src_format_type = GetFormatType(src.info.format);
    if (src_format_type == dst_format_type)
    {
        runtime.CopyImage(dst, src, copies);
        MarkHostContents(dst);
        return;
    }
    UNIMPLEMENTED_IF(dst.info.type != ImageType::e2D);
    UNIMPLEMENTED_IF(src.info.type != ImageType::e2D);
    if (runtime.ShouldReinterpret(dst, src))
    {
        runtime.ReinterpretImage(dst, src, copies);
        MarkHostContents(dst);
        return;
    }
    for (const ImageCopy & copy : copies)
    {
        UNIMPLEMENTED_IF(copy.dst_subresource.num_layers != 1);
        UNIMPLEMENTED_IF(copy.src_subresource.num_layers != 1);
        UNIMPLEMENTED_IF(copy.src_offset != Offset3D{});
        UNIMPLEMENTED_IF(copy.dst_offset != Offset3D{});

        const SubresourceBase dst_base{
            .level = copy.dst_subresource.base_level,
            .layer = copy.dst_subresource.base_layer,
        };
        const SubresourceBase src_base{
            .level = copy.src_subresource.base_level,
            .layer = copy.src_subresource.base_layer,
        };
        const SubresourceExtent dst_extent{.levels = 1, .layers = 1};
        const SubresourceExtent src_extent{.levels = 1, .layers = 1};
        const SubresourceRange dst_range{.base = dst_base, .extent = dst_extent};
        const SubresourceRange src_range{.base = src_base, .extent = src_extent};
        PixelFormat dst_format = dst.info.format;
        if (GetFormatType(src.info.format) == SurfaceType::DepthStencil &&
            GetFormatType(dst_format) == SurfaceType::ColorTexture &&
            BytesPerBlock(dst_format) == 4)
        {
            dst_format = PixelFormat::A8B8G8R8_UNORM;
        }
        const ImageViewInfo dst_view_info(ImageViewType::e2D, dst_format, dst_range);
        const ImageViewInfo src_view_info(ImageViewType::e2D, src.info.format, src_range);
        const auto [dst_framebuffer_id, dst_view_id] = RenderTargetFromImage(dst_id, dst_view_info);
        Framebuffer * const dst_framebuffer = &slot_framebuffers[dst_framebuffer_id];
        const ImageViewId src_view_id = FindOrEmplaceImageView(src_id, src_view_info);
        ImageView & dst_view = slot_image_views[dst_view_id];
        ImageView & src_view = slot_image_views[src_view_id];
        [[maybe_unused]] const Extent3D expected_size{
            .width = std::min(dst_view.size.width, src_view.size.width),
            .height = std::min(dst_view.size.height, src_view.size.height),
            .depth = std::min(dst_view.size.depth, src_view.size.depth),
        };
        const Extent3D scaled_extent = [is_rescaled, expected_size]() {
            if (!is_rescaled)
            {
                return expected_size;
            }
            const Settings::ResolutionScalingInfo & resolution = videoSettings.resolution_info;
            return Extent3D{
                .width = resolution.ScaleUp(expected_size.width),
                .height = resolution.ScaleUp(expected_size.height),
                .depth = expected_size.depth,
            };
        }();
        UNIMPLEMENTED_IF(copy.extent != scaled_extent);

        runtime.ConvertImage(dst_framebuffer, dst_view, src_view);
    }
    MarkHostContents(dst);
}

template <class P>
void TextureCache<P>::BindRenderTarget(ImageViewId * old_id, ImageViewId new_id)
{
    if (*old_id == new_id)
    {
        return;
    }
    if (new_id)
    {
        const ImageViewBase & old_view = slot_image_views[new_id];
        if (True(old_view.flags & ImageViewFlagBits::PreemtiveDownload))
        {
            QueuePreemptiveDownload(slot_images[old_view.image_id], old_view.image_id);
        }
    }
    if (*old_id && True(slot_image_views[*old_id].flags & ImageViewFlagBits::PreemtiveDownload))
    {
        has_pending_readback_commit.store(true, std::memory_order_relaxed);
    }
    *old_id = new_id;
}

template <class P>
std::pair<FramebufferId, ImageViewId> TextureCache<P>::RenderTargetFromImage(
    ImageId image_id, const ImageViewInfo & view_info)
{
    const ImageViewId view_id = FindOrEmplaceImageView(image_id, view_info);
    const ImageBase & image = slot_images[image_id];
    const bool is_rescaled = True(image.flags & ImageFlagBits::Rescaled);
    const bool is_color = GetFormatType(image.info.format) == SurfaceType::ColorTexture;
    const ImageViewId color_view_id = is_color ? view_id : ImageViewId{};
    const ImageViewId depth_view_id = is_color ? ImageViewId{} : view_id;
    Extent3D extent = MipSize(image.info.size, view_info.range.base.level);
    if (is_rescaled)
    {
        const Settings::ResolutionScalingInfo & resolution = videoSettings.resolution_info;
        extent.width = resolution.ScaleUp(extent.width);
        if (image.info.type == ImageType::e2D)
        {
            extent.height = resolution.ScaleUp(extent.height);
        }
    }
    const uint32_t num_samples = image.info.num_samples;
    const auto [samples_x, samples_y] = SamplesLog2(num_samples);
    const FramebufferId framebuffer_id = GetFramebufferId(RenderTargets{
        .color_buffer_ids = {color_view_id},
        .depth_buffer_id = depth_view_id,
        .size = {extent.width >> samples_x, extent.height >> samples_y},
        .is_rescaled = is_rescaled,
    });
    return {framebuffer_id, view_id};
}

template <class P>
bool TextureCache<P>::IsFullClear(ImageViewId id, bool is_color, size_t index,
                                  const VideoCommon::IR::ClearCommand * clear)
{
    if (!id)
    {
        return true;
    }
    const ImageViewBase & image_view = slot_image_views[id];
    const ImageBase & image = slot_images[image_view.image_id];
    const GPUVAddr target_address =
        is_color ? ir_draw->targets->colors[index].address : ir_draw->targets->depth.address;
    if (image_view.size != image.info.size || image.gpu_addr != target_address)
    {
        return false;
    }
    return CanDiscardOnClear(image.info, is_color, index, clear);
}

template <class P>
void TextureCache<P>::CreateChannel(struct Tegra::Control::ChannelState & channel)
{
    VideoCommon::ChannelSetupCaches<TextureCacheChannelInfo>::CreateChannel(channel);
    const std::unordered_map<int32_t, size_t>::iterator it = channel_map.find(channel.bind_id);
    TextureCacheChannelInfo * this_state = &channel_storage[it->second];
    const AddressSpaceRef & this_as_ref = address_spaces[channel.memory_manager->GetID()];
    this_state->gpu_page_table_index = this_as_ref.storage_id * 2;
    this_state->gpu_page_table = &gpu_page_table_storage[this_as_ref.storage_id * 2];
    this_state->sparse_page_table = &gpu_page_table_storage[this_as_ref.storage_id * 2 + 1];
}

/// Bind a channel for execution.
template <class P>
void TextureCache<P>::OnChannelErase(size_t storage_id)
{
    for (RuntimeTableState* const state : {&graphics_runtime_table, &compute_runtime_table}) {
        if (state->channel == &channel_storage[storage_id]) {
            state->channel = nullptr;
        }
    }
    if (runtime_tracked_channel == &channel_storage[storage_id]) {
        UntrackRuntimeDescriptorTables();
        runtime_tracked_channel = nullptr;
    }
    image_view_descriptors.ForgetChannel(storage_id, channel_storage[storage_id].image_views);
}

template <class P>
void TextureCache<P>::OnGPUASRegister([[maybe_unused]] size_t map_id)
{
    gpu_page_table_storage.emplace_back();
    gpu_page_table_storage.emplace_back();
}

} // namespace VideoCommon
