// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <numeric>
#include <optional>
#include <vector>

#include "yuzu_common/range_sets.inc"
#include "yuzu_common/scope_exit.h"
#include "yuzu_video_core/buffer_cache/buffer_cache_base.h"
#include "yuzu_video_core/gpu_write_history.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "video_settings.h"

namespace VideoCommon {
using Core::DEVICE_PAGESIZE;

inline bool SkipsWriteTracking(bool untracked_writes_only) {
    return untracked_writes_only && Settings::IsUntrackedStoreReadbackSkipped();
}

template <class P>
BufferCache<P>::BufferCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, Runtime& runtime_)
    : runtime{runtime_}, device_memory{device_memory_}, memory_tracker{device_memory} {
    // Ensure the first slot is used for the null buffer
    void(slot_buffers.insert(runtime, NullBufferParams{}));
    gpu_modified_ranges.SetOnPages([this](DAddr addr, u64 size, s32 delta) {
        if (delta < 0 && queue_count_releases) {
            device_memory.QueueGpuModifiedRelease(addr, size);
            return;
        }
        device_memory.UpdatePagesGpuModifiedCount(addr, size, delta);
    });
    inline_buffer_id = NULL_BUFFER_ID;
    if constexpr (!IS_OPENGL) {
        // Before any GPU command: engine writes made before the import go untracked
        guest_ram_imported = runtime.InitHostMappedGuestMemory(
            device_memory.PhysicalBase(), device_memory.PhysicalSize(),
            [&device_memory = device_memory_](uint64_t offset, uint64_t size, bool pinned) {
                if (pinned) {
                    device_memory.MarkBackingPinned(offset, size);
                } else {
                    device_memory.UnmarkBackingPinned(offset, size);
                }
            });
        if (guest_ram_imported) {
            device_memory.EnableInPlaceReads();
        }
    }

    if (!runtime.CanReportMemoryUsage()) {
        minimum_memory = DEFAULT_EXPECTED_MEMORY;
        critical_memory = DEFAULT_CRITICAL_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(runtime.GetDeviceLocalMemory());
    const s64 min_spacing_expected = device_local_memory - 1_GiB;
    const s64 min_spacing_critical = device_local_memory - 512_MiB;
    const s64 mem_threshold = std::min(device_local_memory, TARGET_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    minimum_memory = static_cast<u64>(
        std::max(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                 DEFAULT_EXPECTED_MEMORY));
    critical_memory = static_cast<u64>(
        std::max(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                 DEFAULT_CRITICAL_MEMORY));
}

template <class P>
BufferCache<P>::~BufferCache() = default;

template <class P>
void BufferCache<P>::RunGarbageCollector() {
    const bool aggressive_gc = total_used_memory >= critical_memory;
    const u64 ticks_to_destroy = aggressive_gc ? 60 : 120;
    int num_iterations = aggressive_gc ? 64 : 32;
    const auto clean_up = [this, &num_iterations](BufferId buffer_id) {
        if (num_iterations == 0) {
            return true;
        }
        --num_iterations;
        Buffer& buffer = slot_buffers[buffer_id];
        DownloadBufferMemory(buffer);
        DeleteBuffer(buffer_id);
        return false;
    };
    lru_cache.ForEachItemBelow(frame_tick - ticks_to_destroy, clean_up);
}

template <class P>
void BufferCache<P>::TickFrame() {
    // Homebrew console apps don't create or bind any channels, so this will be nullptr.
    if (!channel_state) {
        return;
    }
    runtime.TickFrame(slot_buffers);
    frame_created_buffers.clear();

    // Calculate hits and shots and move hit bits to the right
    const u32 hits = std::reduce(channel_state->uniform_cache_hits.begin(),
                                 channel_state->uniform_cache_hits.end());
    const u32 shots = std::reduce(channel_state->uniform_cache_shots.begin(),
                                  channel_state->uniform_cache_shots.end());
    std::copy_n(channel_state->uniform_cache_hits.begin(),
                channel_state->uniform_cache_hits.size() - 1,
                channel_state->uniform_cache_hits.begin() + 1);
    std::copy_n(channel_state->uniform_cache_shots.begin(),
                channel_state->uniform_cache_shots.size() - 1,
                channel_state->uniform_cache_shots.begin() + 1);
    channel_state->uniform_cache_hits[0] = 0;
    channel_state->uniform_cache_shots[0] = 0;

    const bool skip_preferred = hits * 256 < shots * 251;
    channel_state->uniform_buffer_skip_cache_size = skip_preferred ? DEFAULT_SKIP_CACHE_SIZE : 0;

    // If we can obtain the memory info, use it instead of the estimate.
    if (runtime.CanReportMemoryUsage()) {
        total_used_memory = runtime.GetDeviceMemoryUsage();
    }
    if (total_used_memory >= minimum_memory) {
        RunGarbageCollector();
    }
    ++frame_tick;
    delayed_destruction_ring.Tick();
    RemoveUnusedSparseBuffers();

    for (Async_Buffer& buffer : async_buffers_death_ring) {
        runtime.FreeDeferredStagingBuffer(buffer);
    }
    async_buffers_death_ring.clear();
}

template <class P>
void BufferCache<P>::WriteMemory(DAddr device_addr, u64 size) {
    DiscardOverwrittenGpuData(device_addr, size);
    memory_tracker.MarkRegionAsCpuModified(device_addr, size);
}

template <class P>
void BufferCache<P>::EngineWriteMemory(DAddr device_addr, u64 size) {
    DiscardOverwrittenGpuData(device_addr, size);
    // Guest stores still fault here: untracking would only be undone by the next upload
    memory_tracker.MarkRegionAsCpuModifiedKeepTracking(device_addr, size);
}

template <class P>
void BufferCache<P>::DiscardOverwrittenGpuData(DAddr device_addr, u64 size) {
    // A preceding CPU write can untrack this whole page while other byte ranges
    // still belong to an older GPU download. Cancel those ranges independently
    // of the coarse page predicate before marking another CPU write.
    if (memory_tracker.IsRegionGpuModified(device_addr, size) ||
        (!gpu_modified_ranges.Empty() && gpu_modified_pages.Any(device_addr, size) &&
         IsRegionGpuModified(device_addr, size))) {
        ClearDownload(device_addr, size);
        SubtractGpuModifiedRange(device_addr, size);
    } else {
        InvalidateReadbackReferences(device_addr, size);
    }
}

template <class P>
u64 BufferCache<P>::WriteMemoryAhead(DAddr device_addr, u64 size) {
    const auto holds_gpu_data = [&](DAddr addr, u64 length) {
        return memory_tracker.IsRegionGpuModified(addr, length) ||
               AwaitsProtectedDownload(addr, length) ||
               (!gpu_modified_ranges.Empty() && gpu_write_history.MayHaveWrites(addr, length) &&
                IsRegionGpuModified(addr, length));
    };
    u64 clean = size;
    if (holds_gpu_data(device_addr, size)) {
        clean = 0;
        while (clean < size) {
            const u64 length = std::min<u64>(Core::DEVICE_PAGESIZE, size - clean);
            if (holds_gpu_data(device_addr + clean, length)) {
                break;
            }
            clean += length;
        }
    }
    if (clean != 0) {
        WriteMemory(device_addr, clean);
    }
    return clean;
}

template <class P>
void BufferCache<P>::CoarseWriteMemory(DAddr device_addr, u64 size) {
    gpu_modified_ranges.ForEachNotInRange(device_addr, size, [&](DAddr start, DAddr end) {
        WriteMemory(start, end - start);
    });
}

template <class P>
void BufferCache<P>::CachedWriteMemory(DAddr device_addr, u64 size) {
    const bool is_dirty = IsRegionRegistered(device_addr, size);
    if (!is_dirty) {
        return;
    }
    DAddr aligned_start = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
    DAddr aligned_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
    if (!IsRegionGpuModified(aligned_start, aligned_end - aligned_start)) {
        WriteMemory(device_addr, size);
        return;
    }

    tmp_buffer.resize_destructive(size);
    device_memory.ReadBlockUnsafe(device_addr, tmp_buffer.data(), size);

    InlineMemoryImplementation(device_addr, size, tmp_buffer);
}

template <class P>
bool BufferCache<P>::OnCPUWrite(DAddr device_addr, u64 size) {
    const bool is_dirty = IsRegionRegistered(device_addr, size);
    if (!is_dirty) {
        return false;
    }
    if (memory_tracker.IsRegionGpuModified(device_addr, size)) {
        return true;
    }
    // We already verified memory_tracker.IsRegionGpuModified() is false; avoid
    // scanning the page tracker a second time inside WriteMemory().
    if (!gpu_modified_ranges.Empty() && gpu_modified_pages.Any(device_addr, size) &&
        IsRegionGpuModified(device_addr, size)) {
        ClearDownload(device_addr, size);
        SubtractGpuModifiedRange(device_addr, size);
    } else {
        InvalidateReadbackReferences(device_addr, size);
    }
    memory_tracker.MarkRegionAsCpuModified(device_addr, size);
    return false;
}

template <class P>
std::optional<RasterizerDownloadArea> BufferCache<P>::GetFlushArea(DAddr device_addr,
                                                                              u64 size) {
    std::optional<RasterizerDownloadArea> area{};
    area.emplace();
    DAddr device_addr_start_aligned = Common::AlignDown(device_addr, Core::DEVICE_PAGESIZE);
    DAddr device_addr_end_aligned = Common::AlignUp(device_addr + size, Core::DEVICE_PAGESIZE);
    area->startAddress = device_addr_start_aligned;
    area->endAddress = device_addr_end_aligned;
    if (memory_tracker.IsRegionPreflushable(device_addr, size)) {
        area->preemtive = true;
        return area;
    };
    area->preemtive = !IsRegionGpuModified(device_addr_start_aligned,
                                           device_addr_end_aligned - device_addr_start_aligned);
    memory_tracker.MarkRegionAsPreflushable(device_addr_start_aligned,
                                            device_addr_end_aligned - device_addr_start_aligned);
    return area;
}

template <class P>
void BufferCache<P>::DownloadMemory(DAddr device_addr, u64 size) {
    ForEachBufferInRange(device_addr, size, [&](BufferId, Buffer& buffer) {
        DownloadBufferMemory(buffer, device_addr, size);
    });
}

template <class P>
void BufferCache<P>::InvalidateReadbackReferences(DAddr device_addr, u64 size) {
    if constexpr (!IS_OPENGL) {
        if (!runtime.HasReadbackReferences()) return;
        ForEachBufferInRange(device_addr, size, [&](BufferId, Buffer& buffer) {
            const DAddr begin = std::max(device_addr, buffer.CpuAddr());
            const DAddr end = std::min(device_addr + size, buffer.CpuAddr() + buffer.SizeBytes());
            if (begin < end) runtime.InvalidateReadbackReference(buffer, begin - buffer.CpuAddr(), end - begin);
        });
    }
}

template <class P>
void BufferCache<P>::ClearDownload(DAddr device_addr, u64 size) {
    InvalidateReadbackReferences(device_addr, size);
    async_downloads.DeleteAll(device_addr, size);
    for (Common::RangeSet<DAddr>& ranges : pending_download_ranges) {
        ranges.Subtract(device_addr, size);
    }
    uncommitted_gpu_modified_ranges.Subtract(device_addr, size);
    for (Common::RangeSet<DAddr>& interval_set : committed_gpu_modified_ranges) {
        interval_set.Subtract(device_addr, size);
    }
}

template <class P>
bool BufferCache<P>::AcceptsDMACopy(GPUVAddr src_address, GPUVAddr dest_address, u64 amount) {
    // This path binds one linear device-memory range on each side. A GPU allocation can
    // span unrelated physical pages, so translating only its first byte is insufficient.
    // Leave these transfers to the page-aware guest-memory path before changing cache state.
    if (amount == 0 || amount > std::numeric_limits<u32>::max()) {
        return false;
    }
    const u64 src_contiguous = gpu_memory->MaxContinuousRange(src_address, amount);
    const u64 dst_contiguous = gpu_memory->MaxContinuousRange(dest_address, amount);
    if (src_contiguous != amount || dst_contiguous != amount) {
        return false;
    }
    const std::optional<DAddr> cpu_src_address = gpu_memory->GpuToCpuAddress(src_address);
    const std::optional<DAddr> cpu_dest_address = gpu_memory->GpuToCpuAddress(dest_address);
    if (!cpu_src_address || !cpu_dest_address) {
        return false;
    }
    // vkCmdCopyBuffer does not permit overlapping source/destination memory. Different
    // GPU virtual addresses can also alias the same device-memory range.
    const DAddr distance = *cpu_src_address < *cpu_dest_address
                               ? *cpu_dest_address - *cpu_src_address
                               : *cpu_src_address - *cpu_dest_address;
    if (distance < amount) {
        return false;
    }
    return IsRegionRegistered(*cpu_src_address, amount) ||
           IsRegionRegistered(*cpu_dest_address, amount);
}

template <class P>
bool BufferCache<P>::DMACopy(GPUVAddr src_address, GPUVAddr dest_address, u64 amount) {
    if (!AcceptsDMACopy(src_address, dest_address, amount)) {
        return false;
    }
    // Both translate: AcceptsDMACopy checked them
    const std::optional<DAddr> cpu_src_address = gpu_memory->GpuToCpuAddress(src_address);
    const std::optional<DAddr> cpu_dest_address = gpu_memory->GpuToCpuAddress(dest_address);

    ClearDownload(*cpu_dest_address, amount);

    BufferId buffer_a;
    BufferId buffer_b;
    do {
        channel_state->has_deleted_buffers = false;
        buffer_a = FindBuffer(*cpu_src_address, static_cast<u32>(amount));
        buffer_b = FindBuffer(*cpu_dest_address, static_cast<u32>(amount));
    } while (channel_state->has_deleted_buffers);
    Buffer& src_buffer = slot_buffers[buffer_a];
    Buffer& dest_buffer = slot_buffers[buffer_b];
    SynchronizeBuffer(src_buffer, *cpu_src_address, static_cast<u32>(amount));
    SynchronizeBuffer(dest_buffer, *cpu_dest_address, static_cast<u32>(amount));
    std::array copies{BufferCopy{
        .src_offset = src_buffer.Offset(*cpu_src_address),
        .dst_offset = dest_buffer.Offset(*cpu_dest_address),
        .size = amount,
    }};

    boost::container::small_vector<std::pair<DAddr, size_t>, 4> tmp_intervals;
    auto mirror = [&](DAddr base_address, DAddr base_address_end) {
        const u64 size = base_address_end - base_address;
        const DAddr diff = base_address - *cpu_src_address;
        const DAddr new_base_address = *cpu_dest_address + diff;
        MarkGpuWriteHistory(new_base_address, size);
        tmp_intervals.push_back({new_base_address, size});
        uncommitted_gpu_modified_ranges.Add(new_base_address, size);
        untracked_gpu_writes.Add(new_base_address, size);
    };
    gpu_modified_ranges.ForEachInRange(*cpu_src_address, amount, mirror);
    // This subtraction in this order is important for overlapping copies.
    gpu_modified_ranges.Subtract(*cpu_dest_address, amount);
    const bool has_new_downloads = tmp_intervals.size() != 0;
    for (const std::pair<DAddr, size_t>& pair : tmp_intervals) {
        AddGpuModifiedRange(pair.first, pair.second);
    }
    ClearGpuModifiedPages(*cpu_dest_address, amount);
    const BufferCopy& copy = copies[0];
    src_buffer.MarkUsage(copy.src_offset, copy.size);
    dest_buffer.MarkUsage(copy.dst_offset, copy.size);
    device_memory.InvalidateNativeReadRegion(*cpu_dest_address, amount);
    runtime.CopyBuffer(dest_buffer, src_buffer, copies, true);
    MarkBufferContentChanged(dest_buffer, *cpu_dest_address, amount);
    if (has_new_downloads) {
        MarkRegionAsGpuModified(*cpu_dest_address, amount);
    }

    Tegra::Memory::DeviceGuestMemory<u8, GuestMemoryFlags::UnsafeRead> tmp(device_memory, *cpu_src_address, amount, &tmp_buffer);
    device_memory.PrepareEngineWrite(*cpu_dest_address, amount);
    device_memory.WriteBlockUnsafe(*cpu_dest_address, tmp.data(), amount);
    return true;
}

template <class P>
bool BufferCache<P>::DMAClear(GPUVAddr dst_address, u64 amount, u32 value) {
    const std::optional<DAddr> cpu_dst_address = gpu_memory->GpuToCpuAddress(dst_address);
    if (!cpu_dst_address) {
        return false;
    }
    const bool dest_dirty = IsRegionRegistered(*cpu_dst_address, amount);
    if (!dest_dirty) {
        return false;
    }

    const size_t size = amount * sizeof(u32);
    ClearDownload(*cpu_dst_address, size);
    SubtractGpuModifiedRange(*cpu_dst_address, size);

    const BufferId buffer = FindBuffer(*cpu_dst_address, static_cast<u32>(size));
    Buffer& dest_buffer = slot_buffers[buffer];
    const u32 offset = dest_buffer.Offset(*cpu_dst_address);
    device_memory.InvalidateNativeReadRegion(*cpu_dst_address, size);
    runtime.ClearBuffer(dest_buffer, offset, size, value);
    MarkBufferContentChanged(dest_buffer, *cpu_dst_address, size);
    dest_buffer.MarkUsage(offset, size);
    return true;
}

template <class P>
std::pair<typename P::Buffer*, u32> BufferCache<P>::ObtainBuffer(GPUVAddr gpu_addr, u32 size,
                                                                 ObtainBufferSynchronize sync_info,
                                                                 ObtainBufferOperation post_op) {
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!device_addr) {
        return {&slot_buffers[NULL_BUFFER_ID], 0};
    }
    return ObtainCPUBuffer(*device_addr, size, sync_info, post_op);
}

template <class P>
std::pair<typename P::Buffer*, u32> BufferCache<P>::ObtainCPUBuffer(
    DAddr device_addr, u32 size, ObtainBufferSynchronize sync_info, ObtainBufferOperation post_op) {
    const BufferId buffer_id = FindBuffer(device_addr, size);
    Buffer& buffer = slot_buffers[buffer_id];

    if (buffer_id == NULL_BUFFER_ID) {
        return {&buffer, 0};
    }

    // synchronize op
    switch (sync_info) {
    case ObtainBufferSynchronize::FullSynchronize:
        SynchronizeBuffer(buffer, device_addr, size);
        break;
    default:
        break;
    }

    switch (post_op) {
    case ObtainBufferOperation::MarkAsWritten:
        MarkWrittenBuffer(buffer_id, device_addr, size);
        break;
    case ObtainBufferOperation::DiscardWrite: {
        ClearDownload(device_addr, size);
        SubtractGpuModifiedRange(device_addr, size);
        break;
    }
    default:
        break;
    }

    return {&buffer, buffer.Offset(device_addr)};
}

template <class P>
void BufferCache<P>::BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr,
                                               u32 size) {
    Binding& binding = channel_state->uniform_buffers[stage][index];
    if constexpr (!IS_OPENGL) {
        // Mappings only change under the GPU execution lock: same generation, same translation
        BufferCacheChannelInfo::UniformSource& source =
            channel_state->uniform_sources[stage][index];
        const u64 mapping_generation = gpu_memory->MappingGeneration();
        if (source.deleted_buffers_epoch != deleted_buffers_epoch) {
            binding.buffer_id = BufferId{};
        } else if (source.address == gpu_addr &&
                   source.mapping_generation == mapping_generation && binding.size == size) {
            // A clamped or disabled binding never matches the requested size: it is rebuilt
            return;
        }
        source = {.address = gpu_addr,
                  .mapping_generation = mapping_generation,
                  .deleted_buffers_epoch = deleted_buffers_epoch};
    }
    // Games often bind 64 KiB at the end of a smaller allocation. Past the mapped range the
    // device addresses belong to nothing, and uploading them read unmapped memory.
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddressClamped(gpu_addr, size);
    if (!device_addr || size == 0) {
        binding = NULL_BINDING;
        return;
    }
    if constexpr (!IS_OPENGL) {
        if (binding.device_addr == *device_addr && binding.size == size) {
            return;
        }
    }
    binding = Binding{.device_addr = *device_addr, .size = size};
}

template <class P>
void BufferCache<P>::DisableGraphicsUniformBuffer(size_t stage, u32 index) {
    channel_state->uniform_buffers[stage][index] = NULL_BINDING;
}

template <class P>
bool BufferCache<P>::PrefetchUniform(size_t stage, u32 index, DAddr device_addr, u32 max_size,
                                     UniformPrefetch& prefetch) {
    if constexpr (IS_OPENGL || !UniformPrefetchable<Runtime>) {
        return false;
    } else {
        if (stage >= NUM_STAGES || index >= NUM_GRAPHICS_UNIFORM_BUFFERS) {
            return false;
        }
        const u32 size = std::min(prefetch_sizes[stage][index].load(std::memory_order_relaxed),
                                  max_size);
        const bool read_in_place = guest_ram_imported && size > DEFAULT_SKIP_CACHE_SIZE &&
                                   !device_memory.IsExcludedFromInPlace(device_addr, size);
        if (size == 0 || read_in_place || device_memory.IsEngineWritten(device_addr, size)) {
            return false;
        }
        u8* copy{};
        u32 offset{};
        if (!runtime.AllocatePrefetch(size, offset, copy)) {
            return false;
        }
        if (const u8* const guest = device_memory.GetSpan(device_addr, size)) {
            std::memcpy(copy, guest, size);
        } else {
            device_memory.ReadBlockUnsafe(device_addr, copy, size);
        }
        prefetch = {device_addr, size, offset};
        return true;
    }
}

template <class P>
u64 BufferCache<P>::UniformPrefetchPosition() {
    if constexpr (IS_OPENGL || !UniformPrefetchable<Runtime>) {
        return 0;
    } else {
        return runtime.PrefetchPosition();
    }
}

template <class P>
void BufferCache<P>::ApplyUniformPrefetch(size_t stage, u32 index,
                                          const UniformPrefetch& prefetch) {
    if (stage >= NUM_STAGES || index >= NUM_GRAPHICS_UNIFORM_BUFFERS) {
        return;
    }
    if (prefetch_channel != channel_state) {
        ResetUniformPrefetch(0);
        prefetch_channel = channel_state;
    }
    prefetch_slots[stage][index] = prefetch;
    prefetch_slots_used = true;
}

template <class P>
void BufferCache<P>::ResetUniformPrefetch(u64 position) {
    if (prefetch_slots_used) {
        prefetch_slots = {};
        prefetch_slots_used = false;
    }
    if constexpr (!IS_OPENGL && UniformPrefetchable<Runtime>) {
        if (position != 0) {
            runtime.ReleasePrefetch(position);
        }
    }
}

template <class P>
void BufferCache<P>::UpdateGraphicsBuffers(bool is_indexed) {
    do {
        channel_state->has_deleted_buffers = false;
        DoUpdateGraphicsBuffers(is_indexed);
    } while (channel_state->has_deleted_buffers);
}

template <class P>
void BufferCache<P>::UpdateComputeBuffers() {
    do {
        channel_state->has_deleted_buffers = false;
        DoUpdateComputeBuffers();
    } while (channel_state->has_deleted_buffers);
}

template <class P>
void BufferCache<P>::BindHostGeometryBuffers(bool is_indexed) {
    if (is_indexed) {
        BindHostIndexBuffer();
    } else if constexpr (!HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT) {
        const Tegra::Engines::DrawManager::State& draw_state = maxwell3d->draw_manager->GetDrawState();
        if (draw_state.topology == Maxwell::PrimitiveTopology::Quads ||
            draw_state.topology == Maxwell::PrimitiveTopology::QuadStrip) {
            runtime.BindQuadIndexBuffer(draw_state.topology, draw_state.vertex_buffer.first,
                                        draw_state.vertex_buffer.count);
        }
    }
    BindHostVertexBuffers();
    BindHostTransformFeedbackBuffers();
    if (current_draw_indirect) {
        BindHostDrawIndirectBuffers();
    }
}

template <class P>
bool BufferCache<P>::RebindIndexBuffer() {
    const u64 epoch = deleted_buffers_epoch;
    maxwell3d->dirty.flags[Dirty::IndexBuffer] = true;
    BufferOperations([&] { UpdateIndexBuffer(); });
    if (deleted_buffers_epoch != epoch || channel_state->is_index_buffer_sparse) {
        return false;
    }
    BindHostIndexBuffer();
    return true;
}

template <class P>
bool BufferCache<P>::UpdateKeptDrawBuffers(bool is_indexed) {
    const u64 epoch = deleted_buffers_epoch;
    if (is_indexed) {
        maxwell3d->dirty.flags[Dirty::IndexBuffer] = true;
    }
    BufferOperations([&] {
        if (is_indexed) {
            UpdateIndexBuffer();
        }
        UpdateVertexBuffers();
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            UpdateUniformBuffers(stage);
        }
    });
    return deleted_buffers_epoch == epoch && !(is_indexed && channel_state->is_index_buffer_sparse);
}

template <class P>
bool BufferCache<P>::UpdateKeptGraphicsBuffers(bool is_indexed) {
    const u64 epoch = deleted_buffers_epoch;
    UpdateGraphicsBuffers(is_indexed);
    return deleted_buffers_epoch == epoch && !HasSparseBindings();
}

template <class P>
void BufferCache<P>::BindKeptUniformBuffer(size_t stage, u32 index) {
    u32 binding_index = 0;
    if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
        const u32 lower_slots = (1U << index) - 1;
        binding_index = static_cast<u32>(
            std::popcount(channel_state->enabled_uniform_buffer_masks[stage] & lower_slots));
    }
    BindHostGraphicsUniformBuffer(stage, index, binding_index, true);
}

template <class P>
void BufferCache<P>::BindHostStageBuffers(size_t stage) {
    BindHostGraphicsUniformBuffers(stage);
    BindHostGraphicsStorageBuffers(stage);
    BindHostGraphicsTextureBuffers(stage);
}

template <class P>
void BufferCache<P>::BindHostStageUniformAndStorageBuffers(size_t stage) {
    BindHostGraphicsUniformBuffers(stage);
    BindHostGraphicsStorageBuffers(stage);
}

template <class P>
void BufferCache<P>::BindHostStageTextureBuffers(size_t stage) {
    BindHostGraphicsTextureBuffers(stage);
}

template <class P>
std::tuple<typename P::Buffer*, u32, u32> BufferCache<P>::VertexBufferBinding(u32 index) {
    const Binding& binding = channel_state->vertex_buffers[index];
    if (binding.buffer_id == NULL_BUFFER_ID || binding.size == 0) {
        return {nullptr, 0, 0};
    }
    Buffer& buffer = slot_buffers[binding.buffer_id];
    TouchBuffer(buffer, binding.buffer_id);
    SynchronizeBuffer(buffer, binding.device_addr, binding.size);
    const u32 offset = buffer.Offset(binding.device_addr);
    buffer.MarkUsage(offset, binding.size);
    return {&buffer, offset, binding.size};
}

template <class P>
std::tuple<typename P::Buffer*, u32, u32> BufferCache<P>::IndexBufferBinding() {
    const Binding& binding = channel_state->index_buffer;
    if (binding.size == 0) {
        return {nullptr, 0, 0};
    }
    if (channel_state->is_index_buffer_sparse) {
        const SparseBinding sparse =
            SynchronizeSparseBuffer(channel_state->index_buffer_sparse_gpu_addr, binding.size);
        return {&slot_buffers[sparse.buffer_id], sparse.offset, sparse.size};
    }
    if (binding.buffer_id == NULL_BUFFER_ID) {
        return {nullptr, 0, 0};
    }
    Buffer& buffer = slot_buffers[binding.buffer_id];
    // BindHostIndexBuffer may have bound host widened indices without uploading this buffer.
    // Inline indices are uploaded there and have no guest memory behind them.
    TouchBuffer(buffer, binding.buffer_id);
    if (binding.buffer_id != inline_buffer_id) {
        SynchronizeBuffer(buffer, binding.device_addr, binding.size);
    }
    const u32 offset = buffer.Offset(binding.device_addr);
    buffer.MarkUsage(offset, binding.size);
    return {&buffer, offset, binding.size};
}

template <class P>
void BufferCache<P>::BindHostComputeBuffers() {
    BindHostComputeUniformBuffers();
    binding_compute = true;
    BindHostComputeStorageBuffers();
    BindHostComputeTextureBuffers();
    binding_compute = false;
}

template <class P>
void BufferCache<P>::SetUniformBuffersState(const std::array<u32, NUM_STAGES>& mask,
                                            const UniformBufferSizes* sizes) {
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        if (channel_state->enabled_uniform_buffer_masks != mask) {
            if constexpr (IS_OPENGL) {
                channel_state->fast_bound_uniform_buffers.fill(0);
            }
            channel_state->dirty_uniform_buffers.fill(~u32{0});
            channel_state->uniform_buffer_binding_sizes.fill({});
        }
    }
    channel_state->enabled_uniform_buffer_masks = mask;
    channel_state->uniform_buffer_sizes = sizes;
}

template <class P>
void BufferCache<P>::SetComputeUniformBufferState(u32 mask,
                                                  const ComputeUniformBufferSizes* sizes) {
    channel_state->enabled_compute_uniform_buffer_mask = mask;
    channel_state->compute_uniform_buffer_sizes = sizes;
}

template <class P>
void BufferCache<P>::UnbindGraphicsStorageBuffers(size_t stage) {
    channel_state->enabled_storage_buffers[stage] = 0;
    channel_state->written_storage_buffers[stage] = 0;
    channel_state->untracked_storage_buffers[stage] = 0;
}

template <class P>
void BufferCache<P>::BindGraphicsStorageBuffer(size_t stage, size_t ssbo_index, u32 cbuf_index,
                                               u32 cbuf_offset, bool is_written,
                                               bool untracked_writes_only) {
    channel_state->enabled_storage_buffers[stage] |= 1U << ssbo_index;
    channel_state->written_storage_buffers[stage] |= (is_written ? 1U : 0U) << ssbo_index;
    channel_state->untracked_storage_buffers[stage] |=
        (SkipsWriteTracking(untracked_writes_only) ? 1U : 0U) << ssbo_index;

    const Tegra::Engines::Maxwell3D::State::ShaderStageInfo& cbufs = maxwell3d->state.shader_stages[stage];
    const GPUVAddr ssbo_addr = cbufs.const_buffers[cbuf_index].address + cbuf_offset;
    channel_state->storage_buffers[stage][ssbo_index] =
        StorageBufferBinding(ssbo_addr, cbuf_index, cbuf_offset, is_written);
}

template <class P>
std::pair<GPUVAddr, u32> BufferCache<P>::BindGraphicsStorageBufferRange(size_t stage,
                                                                        size_t ssbo_index,
                                                                        GPUVAddr gpu_addr,
                                                                        u32 size,
                                                                        bool is_written) {
    channel_state->enabled_storage_buffers[stage] |= 1U << ssbo_index;
    const u32 alignment = runtime.GetStorageBufferAlignment();
    const GPUVAddr aligned_gpu_addr = Common::AlignDown(gpu_addr, alignment);
    const u32 aligned_size = static_cast<u32>(gpu_addr - aligned_gpu_addr) + size;
    const std::optional<DAddr> device_addr =
        size != 0 ? gpu_memory->GpuToCpuAddress(aligned_gpu_addr) : std::nullopt;
    if (!device_addr ||
        gpu_memory->MaxContinuousRange(aligned_gpu_addr, aligned_size) != aligned_size) {
        channel_state->storage_buffers[stage][ssbo_index] = NULL_BINDING;
        return {0, 0};
    }
    channel_state->written_storage_buffers[stage] |= (is_written ? 1U : 0U) << ssbo_index;
    channel_state->storage_buffers[stage][ssbo_index] = Binding{
        .device_addr = *device_addr,
        .size = aligned_size,
        .buffer_id = BufferId{},
    };
    return {aligned_gpu_addr, aligned_size};
}

template <class P>
void BufferCache<P>::UnbindGraphicsTextureBuffers(size_t stage) {
    channel_state->enabled_texture_buffers[stage] = 0;
    channel_state->written_texture_buffers[stage] = 0;
    channel_state->image_texture_buffers[stage] = 0;
}

template <class P>
void BufferCache<P>::BindGraphicsTextureBuffer(size_t stage, size_t tbo_index, GPUVAddr gpu_addr,
                                               u32 size, PixelFormat format, bool is_written,
                                               bool is_image) {
    channel_state->enabled_texture_buffers[stage] |= 1U << tbo_index;
    channel_state->written_texture_buffers[stage] |= (is_written ? 1U : 0U) << tbo_index;
    if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
        channel_state->image_texture_buffers[stage] |= (is_image ? 1U : 0U) << tbo_index;
    }
    channel_state->texture_buffers[stage][tbo_index] =
        GetTextureBufferBinding(gpu_addr, size, format);
}

template <class P>
void BufferCache<P>::UnbindComputeStorageBuffers() {
    channel_state->enabled_compute_storage_buffers = 0;
    channel_state->written_compute_storage_buffers = 0;
    channel_state->untracked_compute_storage_buffers = 0;
    channel_state->image_compute_texture_buffers = 0;
}

template <class P>
void BufferCache<P>::BindComputeStorageBuffer(size_t ssbo_index, u32 cbuf_index, u32 cbuf_offset,
                                              bool is_written, bool untracked_writes_only) {
    if (ssbo_index >= channel_state->compute_storage_buffers.size()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Storage buffer index {} exceeds maximum storage buffer count",
                  ssbo_index);
        return;
    }
    channel_state->enabled_compute_storage_buffers |= 1U << ssbo_index;
    channel_state->written_compute_storage_buffers |= (is_written ? 1U : 0U) << ssbo_index;
    channel_state->untracked_compute_storage_buffers |=
        (SkipsWriteTracking(untracked_writes_only) ? 1U : 0U) << ssbo_index;

    const Tegra::Engines::KeplerCompute::LaunchParams& launch_desc = kepler_compute->launch_description;
    ASSERT(((launch_desc.const_buffer_enable_mask >> cbuf_index) & 1) != 0);

    const std::array<Tegra::Engines::KeplerCompute::LaunchParams::ConstBufferConfig, Tegra::Engines::KeplerCompute::NumConstBuffers>& cbufs = launch_desc.const_buffer_config;
    const GPUVAddr ssbo_addr = cbufs[cbuf_index].Address() + cbuf_offset;
    channel_state->compute_storage_buffers[ssbo_index] =
        StorageBufferBinding(ssbo_addr, cbuf_index, cbuf_offset, is_written);
}

template <class P>
void BufferCache<P>::UnbindComputeTextureBuffers() {
    channel_state->enabled_compute_texture_buffers = 0;
    channel_state->written_compute_texture_buffers = 0;
    channel_state->image_compute_texture_buffers = 0;
}

template <class P>
void BufferCache<P>::BindComputeTextureBuffer(size_t tbo_index, GPUVAddr gpu_addr, u32 size,
                                              PixelFormat format, bool is_written, bool is_image) {
    if (tbo_index >= channel_state->compute_texture_buffers.size()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Texture buffer index {} exceeds maximum texture buffer count",
                  tbo_index);
        return;
    }
    channel_state->enabled_compute_texture_buffers |= 1U << tbo_index;
    channel_state->written_compute_texture_buffers |= (is_written ? 1U : 0U) << tbo_index;
    if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
        channel_state->image_compute_texture_buffers |= (is_image ? 1U : 0U) << tbo_index;
    }
    channel_state->compute_texture_buffers[tbo_index] =
        GetTextureBufferBinding(gpu_addr, size, format);
}

template <class P>
void BufferCache<P>::FlushCachedWrites() {
    memory_tracker.FlushCachedWrites();
}

template <class P>
bool BufferCache<P>::HasUncommittedFlushes() const noexcept {
    return !uncommitted_gpu_modified_ranges.Empty() || !committed_gpu_modified_ranges.empty();
}

template <class P>
void BufferCache<P>::AccumulateFlushes() {
    if (uncommitted_gpu_modified_ranges.Empty()) {
        return;
    }
    committed_gpu_modified_ranges.emplace_back(std::move(uncommitted_gpu_modified_ranges));
}

template <class P>
bool BufferCache<P>::ShouldWaitAsyncFlushes() const noexcept {
    return (!async_buffers.empty() && async_buffers.front().has_value());
}

template <class P>
void BufferCache<P>::CommitAsyncFlushesHigh() {
    AccumulateFlushes();
    // Covers buffer and query readbacks only. Where read faults don't wait for image downloads,
    // the fence manager delays the fence for them.
    pending_downloads_protected = device_memory.ProtectsReadCachedPages();

    if (committed_gpu_modified_ranges.empty()) {
        async_buffers.emplace_back(std::optional<Async_Buffer>{});
        return;
    }

    std::deque<Common::RangeSet<DAddr>>::iterator it = committed_gpu_modified_ranges.begin();
    while (it != committed_gpu_modified_ranges.end()) {
        Common::RangeSet<DAddr>& current_intervals = *it;
        std::deque<Common::RangeSet<DAddr>>::iterator next_it = std::next(it);
        while (next_it != committed_gpu_modified_ranges.end()) {
            next_it->ForEach([&current_intervals](DAddr start, DAddr end) {
                current_intervals.Subtract(start, end - start);
            });
            next_it++;
        }
        it++;
    }

    // The bool tells that the bitmap of written pages records every GPU write of the copy
    boost::container::small_vector<std::tuple<BufferCopy, BufferId, bool>, 16> downloads;
    u64 total_size_bytes = 0;
    u64 largest_copy = 0;
    for (const Common::RangeSet<DAddr>& range_set : committed_gpu_modified_ranges) {
        range_set.ForEach([&](DAddr interval_lower, DAddr interval_upper) {
            const std::size_t size = interval_upper - interval_lower;
            const DAddr device_addr = interval_lower;
            ForEachBufferInRange(device_addr, size, [&](BufferId buffer_id, Buffer& buffer) {
                const DAddr buffer_start = buffer.CpuAddr();
                const DAddr buffer_end = buffer_start + buffer.SizeBytes();
                const DAddr new_start = std::max(buffer_start, device_addr);
                const DAddr new_end = std::min(buffer_end, device_addr + size);
                memory_tracker.ForEachDownloadRange(
                    new_start, new_end - new_start, false,
                    [&](u64 device_addr_out, u64 range_size) {
                        const DAddr buffer_addr = buffer.CpuAddr();
                        const auto add_copy = [&](DAddr start, DAddr end, bool tracked) {
                            const u64 new_offset = start - buffer_addr;
                            const u64 new_size = end - start;
                            const BufferCopy next_copy{
                                .src_offset = new_offset,
                                .dst_offset = total_size_bytes,
                                .size = new_size,
                            };
                            // MemoryTracker splits even contiguous ranges at its 4 MiB
                            // manager boundaries. Preserve one transfer when both source
                            // and staging offsets touch, without spanning a buffer or gap.
                            std::tuple<BufferCopy, BufferId, bool>* const last = downloads.empty() ? nullptr : &downloads.back();
                            if (last && std::get<1>(*last) == buffer_id &&
                                std::get<2>(*last) == tracked &&
                                std::get<0>(*last).src_offset + std::get<0>(*last).size ==
                                    next_copy.src_offset &&
                                std::get<0>(*last).dst_offset + std::get<0>(*last).size ==
                                    next_copy.dst_offset) {
                                std::get<0>(*last).size += new_size;
                            } else {
                                downloads.emplace_back(next_copy, buffer_id, tracked);
                            }
                            // Align up to avoid cache conflicts
                            constexpr u64 align = 64ULL;
                            constexpr u64 mask = ~(align - 1ULL);
                            total_size_bytes += (new_size + align - 1) & mask;
                            largest_copy = std::max(largest_copy, new_size);
                        };
                        // Ranges with untracked writes are downloaded whole, the others only
                        // where compute shaders marked their pages
                        const auto add_download = [&](DAddr start, DAddr end) {
                            if constexpr (IS_OPENGL) {
                                add_copy(start, end, false);
                                return;
                            }
                            DAddr tracked_start = start;
                            untracked_gpu_writes.ForEachInRange(
                                start, end - start, [&](DAddr untracked_start, DAddr untracked_end) {
                                    if (tracked_start < untracked_start) {
                                        add_copy(tracked_start, untracked_start, true);
                                    }
                                    add_copy(untracked_start, untracked_end, false);
                                    tracked_start = untracked_end;
                                });
                            if (tracked_start < end) {
                                add_copy(tracked_start, end, true);
                            }
                        };

                        // The tracker reports whole pages. Restrict them to this committed
                        // interval and buffer before intersecting the byte-accurate dirty set.
                        // Otherwise disjoint writes in one page repeatedly download each other,
                        // and a boundary page can include bytes outside this buffer.
                        const DAddr download_start = std::max(device_addr_out, new_start);
                        const DAddr download_end =
                            std::min(device_addr_out + range_size, new_end);
                        if (download_start < download_end) {
                            gpu_modified_ranges.ForEachInRange(
                                download_start, download_end - download_start, add_download);
                        }
                    });
            });
        });
    }
    committed_gpu_modified_ranges.clear();
    if (downloads.empty()) {
        async_buffers.emplace_back(std::optional<Async_Buffer>{});
        return;
    }
    if constexpr (!IS_OPENGL) {
        // Bound the staging memory held by downloads the GPU has not executed yet. Without
        // this, a CPU that is not waiting for the GPU queues copies faster than it runs them.
        const auto retire = [this] {
            incomplete_download_bytes -= incomplete_downloads.front().second;
            incomplete_downloads.pop_front();
        };
        while (!incomplete_downloads.empty() &&
               runtime.IsFree(incomplete_downloads.front().first)) {
            retire();
        }
        while (!incomplete_downloads.empty() &&
               incomplete_download_bytes + total_size_bytes > MAX_INCOMPLETE_DOWNLOAD_BYTES) {
            runtime.Wait(incomplete_downloads.front().first);
            retire();
        }
        incomplete_downloads.emplace_back(runtime.CurrentTick(), total_size_bytes);
        incomplete_download_bytes += total_size_bytes;
    }
    Async_Buffer download_staging = runtime.DownloadStagingBuffer(total_size_bytes, true);
    std::optional<Async_Buffer> flag_staging;
    if constexpr (!IS_OPENGL) {
        u64 flag_bytes = 0;
        for (auto& [copy, id, tracked] : downloads) {
            const DAddr device_addr = slot_buffers[id].CpuAddr() + copy.src_offset;
            tracked = tracked && runtime.CanTrackedReadback(copy, device_addr);
            if (tracked) {
                flag_bytes += TrackedPages(device_addr, copy.size) * sizeof(u32);
            } else if (runtime.CanDifferentialReadback(slot_buffers[id], copy)) {
                flag_bytes += Common::DivCeil(copy.size, 65536ULL) * sizeof(u32);
            }
        }
        if (flag_bytes) flag_staging = runtime.DownloadStagingBuffer(flag_bytes, true);
    }
    std::vector<u64> flag_offsets;
    std::vector<u64> tracked_flag_offsets;
    tracked_flag_offsets.reserve(downloads.size());
    std::vector<Common::ReadbackCpuCopy> cpu_copies;
    if (flag_staging) flag_offsets.reserve(downloads.size());
    if (flag_staging) cpu_copies.reserve(downloads.size());
    u64 next_flag_offset = 0;
    boost::container::small_vector<BufferCopy, 4> normalized_copies;
    Common::RangeSet<DAddr> download_ranges;
    runtime.PreCopyBarrier();
    bool any_tracked = false;
    if constexpr (!IS_OPENGL) {
        any_tracked = std::ranges::any_of(downloads, [](const auto& d) { return std::get<2>(d); });
        if (any_tracked) runtime.PreTrackedReadbackBarrier();
    }
    for (auto& [copy, buffer_id, tracked] : downloads) {
        copy.dst_offset += download_staging.offset;
        const std::array copies{copy};
        BufferCopy second_copy{copy};
        Buffer& buffer = slot_buffers[buffer_id];
        second_copy.src_offset = static_cast<size_t>(buffer.CpuAddr()) + copy.src_offset;
        const DAddr orig_device_addr = static_cast<DAddr>(second_copy.src_offset);
        async_downloads.Add(orig_device_addr, copy.size);
        download_ranges.Add(orig_device_addr, copy.size);
        buffer.MarkUsage(copy.src_offset, copy.size);
        bool differential = false;
        if constexpr (!IS_OPENGL) {
            if (tracked) {
                runtime.TrackedReadback(buffer, download_staging, *flag_staging, copy,
                                        next_flag_offset, orig_device_addr);
            } else if (flag_staging) {
                differential = runtime.DifferentialReadback(buffer, download_staging,
                                                          *flag_staging, copy, next_flag_offset);
            }
            if (!differential) runtime.InvalidateReadbackReference(buffer, copy.src_offset, copy.size);
        }
        if (!tracked) {
            // This copy downloads whatever the GPU wrote there
            untracked_gpu_writes.Subtract(orig_device_addr, copy.size);
        }
        tracked_flag_offsets.push_back(tracked ? next_flag_offset / sizeof(u32)
                                               : std::numeric_limits<u64>::max());
        if (tracked) {
            if (flag_staging) flag_offsets.push_back(std::numeric_limits<u64>::max());
            if (flag_staging) cpu_copies.emplace_back();
            next_flag_offset += TrackedPages(orig_device_addr, copy.size) * sizeof(u32);
        } else if (differential) {
            flag_offsets.push_back(next_flag_offset / sizeof(u32));
            if constexpr (!IS_OPENGL) {
                cpu_copies.push_back({runtime.GetReadbackCpuReference(buffer), copy.src_offset});
            }
            next_flag_offset += Common::DivCeil(copy.size, 65536ULL) * sizeof(u32);
        } else {
            if (flag_staging) flag_offsets.push_back(std::numeric_limits<u64>::max());
            if (flag_staging) cpu_copies.emplace_back();
            runtime.CopyBuffer(download_staging.buffer, buffer, copies, false);
        }
        normalized_copies.push_back(second_copy);
    }
    if constexpr (!IS_OPENGL) {
        if (any_tracked) runtime.PostTrackedReadbackBarrier();
    }
    runtime.PostCopyBarrier();
    pending_downloads.emplace_back(std::move(normalized_copies));
    pending_readback_flags.emplace_back(std::move(flag_staging));
    pending_readback_flag_offsets.emplace_back(std::move(flag_offsets));
    pending_tracked_flag_offsets.emplace_back(std::move(tracked_flag_offsets));
    pending_readback_cpu_copies.emplace_back(std::move(cpu_copies));
    pending_download_ranges.emplace_back(std::move(download_ranges));
    {
        // A CPU access before publication faults and waits for this copy, so the fence need not.
        // Above the limit, those faults cost more than the fence wait they save.
        // When readback waits are skipped, keep the byte ranges registered so CPU stores still
        // wait for publication and cannot be overwritten by an older GPU snapshot.
        boost::container::small_vector<std::pair<DAddr, u64>, 4>& protected_ranges = pending_protected_ranges.emplace_back();
        boost::container::small_vector<std::pair<DAddr, u64>, 4>& read_cached_ranges =
            pending_read_cached_ranges.emplace_back();
        const bool protects_read_cached = device_memory.ProtectsReadCachedPages();
        const bool skip_wait = Settings::IsReadbackWaitSkipped() && protects_read_cached;
        pending_downloads_protected =
            skip_wait || (total_size_bytes <= MAX_PROTECTED_DOWNLOAD_BYTES &&
                          protects_read_cached);
        const bool mark_read_cached = pending_downloads_protected && !skip_wait;
        if (pending_downloads_protected) {
            {
                std::scoped_lock lk{protected_downloads_mutex};
                for (const BufferCopy& copy : pending_downloads.back()) {
                    const DAddr addr = static_cast<DAddr>(copy.src_offset);
                    protected_downloads.Add(addr, copy.size);
                    protected_download_pages.Set(addr, copy.size);
                    protected_ranges.emplace_back(addr, copy.size);
                }
            }
            if (mark_read_cached) {
                VideoCommon::CoalescePageRanges(read_cached_ranges, protected_ranges);
                if (!read_cached_ranges.empty()) {
                    full_read_cached_batches.fetch_add(1, std::memory_order_release);
                    for (const auto& [addr, size] : read_cached_ranges) {
                        device_memory.UpdatePagesReadCachedCount(addr, size, 1);
                    }
                }
            }
        }
        pending_unprotected_downloads.push_back(!pending_downloads_protected);
        unprotected_downloads += pending_downloads_protected ? 0 : 1;
    }
    async_buffers.emplace_back(download_staging);
}

template <class P>
void BufferCache<P>::CommitAsyncFlushes() {
    CommitAsyncFlushesHigh();
}

template <class P>
void BufferCache<P>::PopAsyncFlushes() {
    PopAsyncBuffers();
}

template <class P>
void BufferCache<P>::PopAsyncBuffers() {
    if (async_buffers.empty()) {
        return;
    }
    if (!async_buffers.front().has_value()) {
        async_buffers.pop_front();
        return;
    }
    // The fence manager applies the page releases once the cache mutex is released
    queue_count_releases = true;
    SCOPE_EXIT {
        queue_count_releases = false;
    };
    boost::container::small_vector<BufferCopy, 4>& downloads = pending_downloads.front();
    const Common::RangeSet<DAddr>& ranges = pending_download_ranges.front();
    std::optional<Async_Buffer>& async_buffer = async_buffers.front();
    u8* base = async_buffer->mapped_span.data();
    const size_t base_offset = async_buffer->offset;
    const std::optional<Async_Buffer>& flag_staging = pending_readback_flags.front();
    const std::vector<u64>& flag_offsets = pending_readback_flag_offsets.front();
    const std::vector<Common::ReadbackCpuCopy>& cpu_copies = pending_readback_cpu_copies.front();
    const std::vector<u64>& tracked_flag_offsets = pending_tracked_flag_offsets.front();
    size_t copy_index = 0;
    for (const BufferCopy& copy : downloads) {
        const DAddr device_addr = static_cast<DAddr>(copy.src_offset);
        const u64 dst_offset = copy.dst_offset - base_offset;
        const u8* read_mapped_memory = base + dst_offset;
        const u64 flag_offset = flag_staging ? flag_offsets[copy_index] : std::numeric_limits<u64>::max();
        if (flag_staging && flag_offset != std::numeric_limits<u64>::max()) {
            const u32* flags = reinterpret_cast<const u32*>(flag_staging->mapped_span.data());
            u8* reference = cpu_copies[copy_index].reference->bytes.get() + cpu_copies[copy_index].offset;
            // Keep the whole GPU snapshot, including cancelled guest bytes. A
            // subsequent unchanged epoch still refers to this exact snapshot.
            for (u64 offset = 0, chunk = 0; offset < copy.size; offset += 65536, ++chunk) {
                if (flags[flag_offset + chunk] != 0) {
                    std::memcpy(reference + offset, read_mapped_memory + offset,
                                std::min<u64>(65536, copy.size - offset));
                }
            }
            read_mapped_memory = reference;
        }
        // A range cancelled since this download was committed holds newer data in guest memory,
        // it belongs to a later download if any
        ranges.ForEachInRange(device_addr, copy.size, [&](DAddr alive_start, DAddr alive_end) {
            // Compare the live guest destination even for unchanged GPU chunks:
            // other caches can write RAM without entering WriteMemory(). The
            // reference is regular host RAM, rather than GPU-written staging.
            const u64 tracked_flags = tracked_flag_offsets[copy_index];
            if (tracked_flags == std::numeric_limits<u64>::max()) {
                device_memory.WriteBlockForGpuReadback(alive_start,
                    &read_mapped_memory[alive_start - device_addr], alive_end - alive_start);
            } else {
                // Pages the GPU did not write still hold in guest memory what it has
                const u32* page_flags =
                    reinterpret_cast<const u32*>(flag_staging->mapped_span.data()) + tracked_flags;
                constexpr u64 page_size = 1ULL << WRITE_TRACK_PAGE_BITS;
                const DAddr first_page = device_addr / page_size;
                DAddr run_start = 0;
                DAddr run_end = 0;
                const auto write_run = [&] {
                    if (run_start != run_end) {
                        device_memory.WriteBlockForGpuReadback(
                            run_start, &read_mapped_memory[run_start - device_addr],
                            run_end - run_start);
                    }
                };
                for (DAddr page = alive_start / page_size; page * page_size < alive_end; ++page) {
                    const DAddr start = std::max(alive_start, page * page_size);
                    const DAddr end = std::min(alive_end, (page + 1) * page_size);
                    if (page_flags[page - first_page] == 0) {
                        continue;
                    }
                    if (start != run_end) {
                        write_run();
                        run_start = start;
                    }
                    run_end = end;
                }
                write_run();
            }
            async_downloads.Subtract(alive_start, alive_end - alive_start,
                                     [&](DAddr start, DAddr end) {
                const u64 size = end - start;
                if (uncommitted_gpu_modified_ranges.Empty() && committed_gpu_modified_ranges.empty()) {
                    SubtractGpuModifiedRange(start, size);
                    return;
                }
                // What the GPU wrote again after this download was committed has not reached guest
                // memory, it stays modified until its own download
                downloaded_ranges.Clear();
                downloaded_ranges.Add(start, size);
                const auto keep = [&](DAddr keep_start, DAddr keep_end) {
                    downloaded_ranges.Subtract(keep_start, keep_end - keep_start);
                };
                uncommitted_gpu_modified_ranges.ForEachInRange(start, size, keep);
                for (const Common::RangeSet<DAddr>& committed : committed_gpu_modified_ranges) {
                    committed.ForEachInRange(start, size, keep);
                }
                downloaded_ranges.ForEach([&](DAddr clean_start, DAddr clean_end) {
                    SubtractGpuModifiedRange(clean_start, clean_end - clean_start);
                });
            });
        });

        ++copy_index;
    }
    async_buffers_death_ring.emplace_back(*async_buffer);
    if (flag_staging) async_buffers_death_ring.emplace_back(*flag_staging);
    async_buffers.pop_front();
    pending_downloads.pop_front();
    pending_readback_flags.pop_front();
    pending_readback_flag_offsets.pop_front();
    pending_tracked_flag_offsets.pop_front();
    pending_readback_cpu_copies.pop_front();
    pending_download_ranges.pop_front();
    unprotected_downloads -= pending_unprotected_downloads.front() ? 1 : 0;
    pending_unprotected_downloads.pop_front();
    const boost::container::small_vector<std::pair<DAddr, u64>, 4>& released_ranges = pending_protected_ranges.front();
    const boost::container::small_vector<std::pair<DAddr, u64>, 4>& read_cached_ranges =
        pending_read_cached_ranges.front();
    const bool release_read_cached = !read_cached_ranges.empty();
    for (const auto& [addr, size] : read_cached_ranges) {
        device_memory.QueueReadCachedRelease(addr, size);
    }
    if (!released_ranges.empty()) {
        {
            std::scoped_lock lk{protected_downloads_mutex};
            using PageBits = decltype(protected_download_pages);
            for (const auto& [addr, size] : released_ranges) {
                protected_downloads.Subtract(addr, size);
                // Clear the pages between the downloads still in flight, which keep theirs.
                const DAddr end = Common::AlignUp(addr + size, PageBits::PAGE_SIZE);
                DAddr cursor = Common::AlignDown(addr, PageBits::PAGE_SIZE);
                protected_downloads.ForEachInRange(cursor, end - cursor,
                                                   [&](DAddr begin, DAddr last, s32) {
                    const DAddr kept = Common::AlignDown(begin, PageBits::PAGE_SIZE);
                    if (kept > cursor) {
                        protected_download_pages.Clear(cursor, kept - cursor);
                    }
                    cursor = std::max(cursor, Common::AlignUp(last, PageBits::PAGE_SIZE));
                });
                if (cursor < end) {
                    protected_download_pages.Clear(cursor, end - cursor);
                }
            }
        }
        if (release_read_cached) {
            full_read_cached_batches.fetch_sub(1, std::memory_order_release);
        }
        protected_download_epoch.fetch_add(1, std::memory_order_release);
        protected_download_epoch.notify_all();
    } else if (release_read_cached) {
        full_read_cached_batches.fetch_sub(1, std::memory_order_release);
    }
    pending_protected_ranges.pop_front();
    pending_read_cached_ranges.pop_front();
}

template <class P>
bool BufferCache<P>::IsRegionGpuModified(DAddr addr, size_t size) {
    bool is_dirty = false;
    gpu_modified_ranges.ForEachInRange(addr, size, [&](DAddr, DAddr) { is_dirty = true; });
    return is_dirty;
}

template <class P>
bool BufferCache<P>::IsGpuModifiedRegionProtected(DAddr addr, size_t size) {
    std::scoped_lock lk{protected_downloads_mutex};
    bool covered = true;
    gpu_modified_ranges.ForEachInRange(addr, size, [&](DAddr start, DAddr end) {
        DAddr cursor = start;
        protected_downloads.ForEachInRange(start, end - start, [&](DAddr begin, DAddr last, s32) {
            if (begin > cursor) covered = false;
            cursor = std::max(cursor, last);
        });
        if (cursor < end) covered = false;
    });
    return covered;
}

template <class P>
bool BufferCache<P>::IsRegionRegistered(DAddr addr, size_t size) {
    const DAddr end_addr = addr + size;
    const u64 page_end = Common::DivCeil(end_addr, CACHING_PAGESIZE);
    for (u64 page = addr >> CACHING_PAGEBITS; page < page_end;) {
        const BufferId buffer_id = page_table[page];
        if (!buffer_id) {
            ++page;
            continue;
        }
        Buffer& buffer = slot_buffers[buffer_id];
        const DAddr buf_start_addr = buffer.CpuAddr();
        const DAddr buf_end_addr = buf_start_addr + buffer.SizeBytes();
        if (buf_start_addr < end_addr && addr < buf_end_addr) {
            return true;
        }
        page = Common::DivCeil(end_addr, CACHING_PAGESIZE);
    }
    return false;
}

template <class P>
bool BufferCache<P>::IsRegionCpuModified(DAddr addr, size_t size) {
    return memory_tracker.IsRegionCpuModified(addr, size);
}

template <class P>
void BufferCache<P>::BindHostIndexBuffer() {
    if (channel_state->is_index_buffer_sparse) {
        const SparseBinding sparse = SynchronizeSparseBuffer(
            channel_state->index_buffer_sparse_gpu_addr, channel_state->index_buffer.size);
        Buffer& sparse_buffer = slot_buffers[sparse.buffer_id];
        sparse_buffer.MarkUsage(sparse.offset, sparse.size);
        const Tegra::Engines::DrawManager::State& sparse_draw = maxwell3d->draw_manager->GetDrawState();
        if constexpr (HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT) {
            const u32 first_offset = sparse.offset + sparse_draw.index_buffer.first *
                                                         sparse_draw.index_buffer.FormatSizeInBytes();
            runtime.BindIndexBuffer(sparse_buffer, first_offset, sparse.size);
        } else {
            const u32 index_bytes = sparse_draw.index_buffer.FormatSizeInBytes();
            const u32 idx_first = current_draw_indirect ? 0u : sparse_draw.index_buffer.first;
            const u32 idx_count = current_draw_indirect && index_bytes != 0
                                      ? sparse.size / index_bytes
                                      : sparse_draw.index_buffer.count;
            runtime.BindIndexBuffer(sparse_draw.topology, sparse_draw.index_buffer.format,
                                    idx_first, idx_count, sparse_buffer, sparse.offset,
                                    sparse.size);
        }
        return;
    }
    Buffer& buffer = slot_buffers[channel_state->index_buffer.buffer_id];
    TouchBuffer(buffer, channel_state->index_buffer.buffer_id);
    const u32 offset = buffer.Offset(channel_state->index_buffer.device_addr);
    const u32 size = channel_state->index_buffer.size;
    const Tegra::Engines::DrawManager::State& draw_state = maxwell3d->draw_manager->GetDrawState();
    if constexpr (requires {
                      runtime.BindHostQuadIndexBuffer(std::span<const u8>{}, Maxwell::IndexFormat{},
                                                      u32{}, u32{}, bool{});
                  }) {
        // Quads need their indices rewritten into triangles. The conversion pass ends the
        // render pass, a full attachment store and reload on tilers, and quad-heavy titles
        // (Fast RMX) issue ~150 such draws a frame. Expand indices only the CPU wrote on the
        // host instead. The pass reads `count` indices from the start of the binding.
        constexpr u64 HOST_QUAD_LIMIT = static_cast<u64>(256_KiB);
        const bool is_quads = draw_state.topology == Maxwell::PrimitiveTopology::Quads;
        const bool is_strip = draw_state.topology == Maxwell::PrimitiveTopology::QuadStrip;
        const u32 count = draw_state.index_buffer.count;
        const u64 quad_bytes_64 = u64{count} * u64{draw_state.index_buffer.FormatSizeInBytes()};
        const DAddr address = channel_state->index_buffer.device_addr;
        if ((is_quads || is_strip) && count >= 4 && !current_draw_indirect &&
            draw_state.inline_index_draw_indexes.empty() && quad_bytes_64 <= u64{size} &&
            quad_bytes_64 <= HOST_QUAD_LIMIT) {
            const u32 quad_bytes = static_cast<u32>(quad_bytes_64);
            if (!memory_tracker.IsRegionGpuModified(address, quad_bytes) &&
                !IsRegionGpuModified(address, quad_bytes)) {
                host_quad_indices.resize_destructive(quad_bytes);
                device_memory.ReadBlockUnsafe(address, host_quad_indices.data(), quad_bytes);
                runtime.BindHostQuadIndexBuffer(
                    std::span<const u8>(host_quad_indices.data(), quad_bytes),
                    draw_state.index_buffer.format, draw_state.index_buffer.first, count, is_strip);
                return;
            }
        }
    }
    if constexpr (requires { runtime.BindHostUint8IndexBuffer(std::span<const u8>{}, u32{}, bool{}); }) {
        // Without uint8 index support each such draw needs a conversion pass, which ends the
        // render pass. Widen small index ranges that only the CPU wrote on the host instead.
        // Direct draws read [first, first + count) only; indirect ones may read the whole binding.
        constexpr u32 HOST_WIDEN_LIMIT = static_cast<u32>(64_KiB);
        constexpr u32 HOST_WIDEN_MAX_BINDING = static_cast<u32>(4_MiB);
        const u32 skip = current_draw_indirect ? 0 : std::min(draw_state.index_buffer.first, size);
        const DAddr address = channel_state->index_buffer.device_addr + skip;
        const u32 widen_size =
            current_draw_indirect ? size : std::min(draw_state.index_buffer.count, size - skip);
        if (draw_state.index_buffer.format == Maxwell::IndexFormat::UnsignedByte &&
            draw_state.topology != Maxwell::PrimitiveTopology::Quads &&
            draw_state.topology != Maxwell::PrimitiveTopology::QuadStrip &&
            draw_state.inline_index_draw_indexes.empty() && widen_size != 0 &&
            widen_size <= HOST_WIDEN_LIMIT && size <= HOST_WIDEN_MAX_BINDING &&
            runtime.WidensUint8IndicesOnHost() &&
            !memory_tracker.IsRegionGpuModified(address, widen_size) &&
            !IsRegionGpuModified(address, widen_size)) {
            host_uint8_indices.resize_destructive(widen_size);
            device_memory.ReadBlockUnsafe(address, host_uint8_indices.data(), widen_size);
            runtime.BindHostUint8IndexBuffer(
                std::span<const u8>(host_uint8_indices.data(), widen_size), skip,
                maxwell3d->regs.primitive_restart.enabled != 0);
            return;
        }
    }
    if (!draw_state.inline_index_draw_indexes.empty()) [[unlikely]] {
        if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
            Async_Buffer upload_staging = runtime.UploadStagingBuffer(size);
            std::array<BufferCopy, 1> copies{
                {BufferCopy{.src_offset = upload_staging.offset, .dst_offset = 0, .size = size}}};
            std::memcpy(upload_staging.mapped_span.data(),
                        draw_state.inline_index_draw_indexes.data(), size);
            runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true);
        } else {
            buffer.ImmediateUpload(0, draw_state.inline_index_draw_indexes);
        }
    } else {
        SynchronizeBuffer(buffer, channel_state->index_buffer.device_addr, size);
    }
    if constexpr (HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT) {
        const u32 new_offset =
            offset + draw_state.index_buffer.first * draw_state.index_buffer.FormatSizeInBytes();
        runtime.BindIndexBuffer(buffer, new_offset, size);
    } else {
        buffer.MarkUsage(offset, size);
        const u32 index_bytes = draw_state.index_buffer.FormatSizeInBytes();
        const u32 idx_first = current_draw_indirect ? 0u : draw_state.index_buffer.first;
        const u32 idx_count = current_draw_indirect && index_bytes != 0
                                  ? size / index_bytes
                                  : draw_state.index_buffer.count;
        runtime.BindIndexBuffer(draw_state.topology, draw_state.index_buffer.format, idx_first,
                                idx_count, buffer, offset, size);
    }
}

template <class P>
void BufferCache<P>::BindHostVertexBuffers() {
    HostBindings<typename P::Buffer> host_bindings;
    bool any_valid{false};
    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    for (u32 index = 0; index < NUM_VERTEX_BUFFERS; ++index) {
        const Binding& binding = channel_state->vertex_buffers[index];
        if (binding.buffer_id != NULL_BUFFER_ID && binding.size != 0) {
            Buffer& buffer = slot_buffers[binding.buffer_id];
            TouchBuffer(buffer, binding.buffer_id);
            SynchronizeBuffer(buffer, binding.device_addr, binding.size);
        }
        if (!flags[Dirty::VertexBuffer0 + index]) {
            if (binding.buffer_id != NULL_BUFFER_ID && binding.size != 0) {
                if constexpr (requires(Buffer& b) { b.TouchUsageTick(); }) {
                    Buffer& buffer = slot_buffers[binding.buffer_id];
                    // Keep last_usage_tick current so CanDirectUpload never overwrites a
                    // live vertex buffer that stays bound across submissions without dirtying;
                    // only mark byte ranges in UsageTracker for compact VBs (<= 256 KiB) so
                    // giant shared arenas (16-64 MiB limits) don't block CanReorderUpload on
                    // disjoint draws and shatter render passes.
                    if (binding.size <= 256_KiB) {
                        buffer.MarkUsage(buffer.Offset(binding.device_addr), binding.size);
                    } else {
                        buffer.TouchUsageTick();
                    }
                }
            }
            continue;
        }
        flags[Dirty::VertexBuffer0 + index] = false;

        host_bindings.min_index = std::min(host_bindings.min_index, index);
        host_bindings.max_index = std::max(host_bindings.max_index, index);
        any_valid = true;
    }

    if (any_valid) {
        host_bindings.max_index++;
        for (u32 index = host_bindings.min_index; index < host_bindings.max_index; index++) {
            flags[Dirty::VertexBuffer0 + index] = false;

            const Binding& binding = channel_state->vertex_buffers[index];
            Buffer& buffer = slot_buffers[binding.buffer_id];

            const u32 stride = maxwell3d->regs.vertex_streams[index].stride;
            const u32 offset = buffer.Offset(binding.device_addr);
            buffer.MarkUsage(offset, binding.size);

            host_bindings.buffers.push_back(&buffer);
            host_bindings.offsets.push_back(offset);
            host_bindings.sizes.push_back(binding.size);
            host_bindings.strides.push_back(stride);
        }
        runtime.BindVertexBuffers(host_bindings);
    }
}

template <class P>
void BufferCache<P>::BindHostDrawIndirectBuffers() {
    const auto bind_buffer = [this](const Binding& binding) {
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        SynchronizeBuffer(buffer, binding.device_addr, binding.size);
        if (binding.buffer_id != NULL_BUFFER_ID && binding.size != 0) {
            buffer.MarkUsage(buffer.Offset(binding.device_addr), binding.size);
        }
    };
    if (current_draw_indirect->include_count) {
        bind_buffer(channel_state->count_buffer_binding);
    }
    bind_buffer(channel_state->indirect_buffer_binding);
}

template <class P>
void BufferCache<P>::BindHostGraphicsUniformBuffers(size_t stage) {
    u32 dirty = ~0U;
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        dirty = std::exchange(channel_state->dirty_uniform_buffers[stage], 0);
    }
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_uniform_buffer_masks[stage], [&](u32 index) {
        const bool needs_bind = ((dirty >> index) & 1) != 0;
        BindHostGraphicsUniformBuffer(stage, index, binding_index, needs_bind);
        if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
            ++binding_index;
        }
    });
}

template <class P>
void BufferCache<P>::BindHostGraphicsUniformBuffer(size_t stage, u32 index, u32 binding_index,
                                                   bool needs_bind) {
    const Binding& binding = channel_state->uniform_buffers[stage][index];
    const DAddr device_addr = binding.device_addr;
    const u32 size = std::min(binding.size, (*channel_state->uniform_buffer_sizes)[stage][index]);
    const bool rewritten_every_draw = size <= channel_state->uniform_buffer_skip_cache_size;
    const bool gpu_modified = gpu_write_history.MayHaveWrites(device_addr, size) &&
                              memory_tracker.IsRegionGpuModified(device_addr, size);
    if constexpr (!IS_OPENGL) {
        const bool in_place = guest_ram_imported && binding.buffer_id != NULL_BUFFER_ID &&
                              !rewritten_every_draw && !gpu_modified &&
                              !device_memory.IsExcludedFromInPlace(device_addr, size);
        if (in_place) {
            if (const u8* const pointer = device_memory.GetSpan(device_addr, size);
                pointer && runtime.BindHostMappedUniformBuffer(pointer, size)) {
                device_memory.HoldInPlaceRead(device_addr, size, runtime.CurrentTick());
                return;
            }
        }
    }
    Buffer& buffer = slot_buffers[binding.buffer_id];
    TouchBuffer(buffer, binding.buffer_id);
    bool stream_modified_uniform{};
    if constexpr (!IS_OPENGL) {
        // A CPU-written uniform range that an earlier draw of this frame uses cannot be
        // uploaded ahead of the render pass. Stream a copy instead of ending the pass.
        stream_modified_uniform = !rewritten_every_draw && !gpu_modified &&
            binding.buffer_id != NULL_BUFFER_ID &&
            runtime.ShouldStreamUniformBuffer(buffer, buffer.Offset(device_addr), size) &&
            memory_tracker.IsRegionCpuModified(device_addr, size);
    }
    const bool use_fast_buffer = binding.buffer_id != NULL_BUFFER_ID &&
                                 (rewritten_every_draw || stream_modified_uniform) &&
                                 !gpu_modified;
    if (use_fast_buffer) {
        if constexpr (IS_OPENGL) {
            if (runtime.HasFastBufferSubData()) {
                // Fast path for Nvidia
                const bool should_fast_bind =
                    !HasFastUniformBufferBound(stage, binding_index) ||
                    channel_state->uniform_buffer_binding_sizes[stage][binding_index] != size;
                if (should_fast_bind) {
                    // We only have to bind when the currently bound buffer is not the fast version
                    channel_state->fast_bound_uniform_buffers[stage] |= 1U << binding_index;
                    channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
                    runtime.BindFastUniformBuffer(stage, binding_index, size);
                }
                const std::span<const u8> span = ImmediateBufferWithData(device_addr, size);
                runtime.PushFastUniformBuffer(stage, binding_index, span);
                return;
            }
        }
        if constexpr (IS_OPENGL) {
            channel_state->fast_bound_uniform_buffers[stage] |= 1U << binding_index;
            channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
        }
        if constexpr (!IS_OPENGL && UniformPrefetchable<Runtime>) {
            if (prefetch_sizes[stage][index].load(std::memory_order_relaxed) < size) {
                prefetch_sizes[stage][index].store(size, std::memory_order_relaxed);
            }
            // An engine write recorded before this draw lands after the decode thread copied
            const UniformPrefetch& prefetched = prefetch_slots[stage][index];
            if (prefetched.size != 0 && prefetched.size >= size &&
                prefetched.device_addr == device_addr &&
                prefetch_channel == channel_state &&
                !device_memory.IsEngineWritten(device_addr, size)) {
                runtime.BindPrefetchedUniform(prefetched.offset, size);
                return;
            }
        }
        // A same-tick allocation can serve repeated, byte-identical small uniforms. On
        // changing data the adaptive helper falls back to the normal streaming cost.
        if constexpr (!IS_OPENGL && StreamUniformReusable<Runtime>) {
            if (uniform_stream_reuse.Bind(runtime, device_memory, stage, index, binding_index,
                                          device_addr, size)) {
                return;
            }
        }
        // Stream buffer path to avoid stalling on non-Nvidia drivers or Vulkan
        const std::span<u8> span = runtime.BindMappedUniformBuffer(stage, binding_index, size);
        device_memory.ReadBlockUnsafe(device_addr, span.data(), size);
        return;
    }
    // Classic cached path
    const bool sync_cached = SynchronizeBuffer(buffer, device_addr, size);
    if (sync_cached) {
        ++channel_state->uniform_cache_hits[0];
    }
    ++channel_state->uniform_cache_shots[0];

    // Skip binding if it's not needed and if the bound buffer is not the fast version
    // This exists to avoid instances where the fast buffer is bound and a GPU write happens
    needs_bind |= HasFastUniformBufferBound(stage, binding_index);
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        needs_bind |= channel_state->uniform_buffer_binding_sizes[stage][binding_index] != size;
    }
    if (!needs_bind) {
        return;
    }
    const u32 offset = buffer.Offset(device_addr);
    if constexpr (IS_OPENGL) {
        // Fast buffer will be unbound
        channel_state->fast_bound_uniform_buffers[stage] &= ~(1U << binding_index);

        // Mark the index as dirty if offset doesn't match
        const bool is_copy_bind = offset != 0 && !runtime.SupportsNonZeroUniformOffset();
        channel_state->dirty_uniform_buffers[stage] |= (is_copy_bind ? 1U : 0U) << index;
    }
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
    }
    buffer.MarkUsage(offset, size);
    if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
        runtime.BindUniformBuffer(stage, binding_index, buffer, offset, size);
    } else {
        runtime.BindUniformBuffer(buffer, offset, size);
    }
}

template <class P>
void BufferCache<P>::BindHostGraphicsStorageBuffers(size_t stage) {
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](u32 index) {
        const Binding& binding = channel_state->storage_buffers[stage][index];
        const bool is_written = ((channel_state->written_storage_buffers[stage] >> index) & 1) != 0;
        const bool track_writes =
            ((channel_state->untracked_storage_buffers[stage] >> index) & 1) == 0;
        if (const GPUVAddr sparse_addr = binding.is_sparse ? binding.sparse_gpu_addr
                                                           : FindSparseAlias(binding, is_written)) {
            const SparseBinding sparse = SynchronizeSparseBuffer(sparse_addr, binding.size);
            Buffer& sparse_buffer = slot_buffers[sparse.buffer_id];
            sparse_buffer.MarkUsage(sparse.offset, sparse.size);
            if (is_written) {
                MarkSparseWrite(sparse_addr, binding.size);
            }
            if constexpr (NEEDS_BIND_STORAGE_INDEX) {
                runtime.BindStorageBuffer(stage, binding_index, sparse_buffer, sparse.offset,
                                          sparse.size, is_written);
                ++binding_index;
            } else {
                runtime.BindStorageBuffer(sparse_buffer, sparse.offset, sparse.size, is_written);
            }
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const u32 offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, size);

        if (is_written) {
            if (track_writes) {
                MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);
            } else {
                MarkWrittenWithoutReadback(binding.buffer_id, binding.device_addr, size);
            }
        }

        if constexpr (NEEDS_BIND_STORAGE_INDEX) {
            runtime.BindStorageBuffer(stage, binding_index, buffer, offset, size, is_written);
            ++binding_index;
        } else {
            runtime.BindStorageBuffer(buffer, offset, size, is_written);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostGraphicsTextureBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](u32 index) {
        const TextureBufferBinding& binding = channel_state->texture_buffers[stage][index];
        if (binding.is_sparse) {
            const SparseBinding sparse =
                SynchronizeSparseBuffer(binding.sparse_gpu_addr, binding.size);
            slot_buffers[sparse.buffer_id].MarkUsage(sparse.offset, sparse.size);
            runtime.BindTextureBuffer(slot_buffers[sparse.buffer_id], sparse.offset, sparse.size,
                                      binding.format);
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const bool is_written = ((channel_state->written_texture_buffers[stage] >> index) & 1) != 0;
        if (is_written) {
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);
        }

        const u32 offset = buffer.Offset(binding.device_addr);
        const PixelFormat format = binding.format;
        buffer.MarkUsage(offset, size);
        if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
            if (((channel_state->image_texture_buffers[stage] >> index) & 1) != 0) {
                runtime.BindImageBuffer(buffer, offset, size, format);
            } else {
                runtime.BindTextureBuffer(buffer, offset, size, format);
            }
        } else {
            runtime.BindTextureBuffer(buffer, offset, size, format);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostTransformFeedbackBuffers() {
    if (maxwell3d->regs.transform_feedback_enabled == 0) {
        return;
    }
    HostBindings<typename P::Buffer> host_bindings;
    for (u32 index = 0; index < NUM_TRANSFORM_FEEDBACK_BUFFERS; ++index) {
        const Binding& binding = channel_state->transform_feedback_buffers[index];
        if (maxwell3d->regs.transform_feedback.controls[index].varying_count == 0 &&
            maxwell3d->regs.transform_feedback.controls[index].stride == 0) {
            break;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);

        const u32 offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, size);
        host_bindings.buffers.push_back(&buffer);
        host_bindings.offsets.push_back(offset);
        host_bindings.sizes.push_back(size);
    }
    if (host_bindings.buffers.size() > 0) {
        runtime.BindTransformFeedbackBuffers(host_bindings);
    }
}

template <class P>
void BufferCache<P>::BindHostComputeUniformBuffers() {
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        // Mark all uniform buffers as dirty
        channel_state->dirty_uniform_buffers.fill(~u32{0});
        channel_state->fast_bound_uniform_buffers.fill(0);
    }
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](u32 index) {
        const Binding& binding = channel_state->compute_uniform_buffers[index];
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const u32 size =
            std::min(binding.size, (*channel_state->compute_uniform_buffer_sizes)[index]);
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const u32 offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, size);

        if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
            runtime.BindComputeUniformBuffer(binding_index, buffer, offset, size);
            ++binding_index;
        } else {
            runtime.BindUniformBuffer(buffer, offset, size);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostComputeStorageBuffers() {
    u32 binding_index = 0;
    u32 write_slot = 0;
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](u32 index) {
        const Binding& binding = channel_state->compute_storage_buffers[index];
        const bool is_written =
            ((channel_state->written_compute_storage_buffers >> index) & 1) != 0;
        const bool track_writes =
            ((channel_state->untracked_compute_storage_buffers >> index) & 1) == 0;
        if (const GPUVAddr sparse_addr = binding.is_sparse ? binding.sparse_gpu_addr
                                                           : FindSparseAlias(binding, is_written)) {
            const SparseBinding sparse = SynchronizeSparseBuffer(sparse_addr, binding.size);
            Buffer& sparse_buffer = slot_buffers[sparse.buffer_id];
            sparse_buffer.MarkUsage(sparse.offset, sparse.size);
            if (is_written) {
                ++write_slot;
                MarkSparseWrite(sparse_addr, binding.size);
            }
            if constexpr (NEEDS_BIND_STORAGE_INDEX) {
                runtime.BindComputeStorageBuffer(binding_index, sparse_buffer, sparse.offset,
                                                 sparse.size, is_written);
                ++binding_index;
            } else {
                runtime.BindStorageBuffer(sparse_buffer, sparse.offset, sparse.size, is_written);
            }
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const u32 offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, size);

        if (is_written) {
            const bool tracked = SetWriteTrackingSlot(write_slot++, binding.device_addr, 1);
            if (track_writes) {
                MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, tracked);
            } else {
                MarkWrittenWithoutReadback(binding.buffer_id, binding.device_addr, size);
            }
        }

        if constexpr (NEEDS_BIND_STORAGE_INDEX) {
            runtime.BindComputeStorageBuffer(binding_index, buffer, offset, size, is_written);
            ++binding_index;
        } else {
            runtime.BindStorageBuffer(buffer, offset, size, is_written);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostComputeTextureBuffers() {
    // Slots of written image buffers follow those of written storage buffers
    u32 write_slot = static_cast<u32>(std::popcount(channel_state->enabled_compute_storage_buffers &
                                                    channel_state->written_compute_storage_buffers));
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](u32 index) {
        const TextureBufferBinding& binding = channel_state->compute_texture_buffers[index];
        const bool is_written =
            ((channel_state->written_compute_texture_buffers >> index) & 1) != 0;
        const u32 slot = is_written ? write_slot++ : 0;
        if (binding.is_sparse) {
            const SparseBinding sparse =
                SynchronizeSparseBuffer(binding.sparse_gpu_addr, binding.size);
            slot_buffers[sparse.buffer_id].MarkUsage(sparse.offset, sparse.size);
            runtime.BindTextureBuffer(slot_buffers[sparse.buffer_id], sparse.offset, sparse.size,
                                      binding.format);
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        if (is_written) {
            // A null or unmapped image buffer has no format to size its texels with
            const bool tracked =
                binding.device_addr != 0 && binding.format != PixelFormat::Invalid &&
                SetWriteTrackingSlot(slot, binding.device_addr,
                                     VideoCore::Surface::BytesPerBlock(binding.format));
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, tracked);
        }

        const u32 offset = buffer.Offset(binding.device_addr);
        const PixelFormat format = binding.format;
        buffer.MarkUsage(offset, size);
        if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
            if (((channel_state->image_compute_texture_buffers >> index) & 1) != 0) {
                runtime.BindImageBuffer(buffer, offset, size, format);
            } else {
                runtime.BindTextureBuffer(buffer, offset, size, format);
            }
        } else {
            runtime.BindTextureBuffer(buffer, offset, size, format);
        }
    });
}

template <class P>
void BufferCache<P>::DoUpdateGraphicsBuffers(bool is_indexed) {
    ++sparse_bind_tick;
    has_bound_sparse = false;
    has_written_sparse = false;
    BufferOperations([&]() {
        if (is_indexed) {
            UpdateIndexBuffer();
        }
        UpdateVertexBuffers();
        UpdateTransformFeedbackBuffers();
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            UpdateUniformBuffers(stage);
            UpdateStorageBuffers(stage);
            UpdateTextureBuffers(stage);
        }
        if (current_draw_indirect) {
            UpdateDrawIndirect();
        }
    });
}

template <class P>
void BufferCache<P>::DoUpdateComputeBuffers() {
    ++sparse_bind_tick;
    has_bound_sparse = false;
    has_written_sparse = false;
    BufferOperations([&]() {
        UpdateComputeUniformBuffers();
        UpdateComputeStorageBuffers();
        UpdateComputeTextureBuffers();
    });
}

template <class P>
void BufferCache<P>::UpdateIndexBuffer() {
    // We have to check for the dirty flags and index count
    // The index count is currently changed without updating the dirty flags
    const Tegra::Engines::DrawManager::State& draw_state = maxwell3d->draw_manager->GetDrawState();
    const Tegra::Engines::IndexBuffer& index_buffer_ref = draw_state.index_buffer;
    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (!flags[Dirty::IndexBuffer]) {
        return;
    }
    flags[Dirty::IndexBuffer] = false;
    channel_state->is_index_buffer_sparse = false;
    if (!draw_state.inline_index_draw_indexes.empty()) [[unlikely]] {
        u32 inline_index_size = static_cast<u32>(draw_state.inline_index_draw_indexes.size());
        u32 buffer_size = Common::AlignUp(inline_index_size, CACHING_PAGESIZE);
        if (inline_buffer_id == NULL_BUFFER_ID) [[unlikely]] {
            inline_buffer_id = CreateBuffer(0, buffer_size);
        }
        if (slot_buffers[inline_buffer_id].SizeBytes() < buffer_size) [[unlikely]] {
            slot_buffers.erase(inline_buffer_id);
            inline_buffer_id = CreateBuffer(0, buffer_size);
        }
        channel_state->index_buffer = Binding{
            .device_addr = 0,
            .size = inline_index_size,
            .buffer_id = inline_buffer_id,
        };
        return;
    }

    const GPUVAddr gpu_addr_begin = index_buffer_ref.StartAddress();
    const GPUVAddr gpu_addr_end = index_buffer_ref.EndAddress();
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr_begin);
    const u32 address_size = static_cast<u32>(gpu_addr_end - gpu_addr_begin);
    const u32 draw_size =
        (index_buffer_ref.count + index_buffer_ref.first) * index_buffer_ref.FormatSizeInBytes();
    const u32 size = std::min(address_size, draw_size);
    if (size == 0 || !device_addr) {
        channel_state->index_buffer = NULL_BINDING;
        return;
    }
    if (!gpu_memory->IsContinuousRange(gpu_addr_begin, size)) {
        UpdateSparseBuffer(gpu_addr_begin, size);
        channel_state->is_index_buffer_sparse = true;
        channel_state->index_buffer_sparse_gpu_addr = gpu_addr_begin;
        channel_state->index_buffer = Binding{
            .device_addr = *device_addr,
            .size = size,
            .buffer_id = BufferId{},
        };
        return;
    }
    channel_state->index_buffer = Binding{
        .device_addr = *device_addr,
        .size = size,
        .buffer_id = FindBuffer(*device_addr, size),
    };
}

template <class P>
void BufferCache<P>::UpdateVertexBuffers() {
    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (!maxwell3d->dirty.flags[Dirty::VertexBuffers]) {
        return;
    }
    flags[Dirty::VertexBuffers] = false;

    for (u32 index = 0; index < NUM_VERTEX_BUFFERS; ++index) {
        UpdateVertexBuffer(index);
    }
}

template <class P>
void BufferCache<P>::UpdateVertexBuffer(u32 index) {
    if (!maxwell3d->dirty.flags[Dirty::VertexBuffer0 + index]) {
        return;
    }
    const Maxwell::VertexStream& array = maxwell3d->regs.vertex_streams[index];
    if constexpr (!IS_OPENGL) {
        // Rebasing a vertex buffer does not change its input layout. On Vulkan devices
        // without extended dynamic state, only a changed stride requires a refresh.
        if (runtime.NeedsVertexInputStrideTracking()) {
            runtime.NotifyVertexBufferStride(index, array.stride, maxwell3d->dirty.flags);
        }
    }
    if (array.enable == 0) {
        channel_state->vertex_buffers[index] = NULL_BINDING;
        maxwell3d->dirty.flags[Dirty::VertexBuffer0 + index] = false;
        return;
    }
    const Maxwell::VertexStreamLimit& limit = maxwell3d->regs.vertex_stream_limits[index];
    const GPUVAddr gpu_addr_begin = array.Address();
    const GPUVAddr gpu_addr_end = limit.Address() + 1;
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr_begin);
    const u32 address_size = static_cast<u32>(gpu_addr_end - gpu_addr_begin);
    u32 size = address_size; // TODO: Analyze stride and number of vertices
    if (size == 0 || !device_addr) {
        channel_state->vertex_buffers[index] = NULL_BINDING;
        return;
    }
    if (!gpu_memory->IsWithinGPUAddressRange(gpu_addr_end) || size >= 64_MiB) {
        size = static_cast<u32>(gpu_memory->MaxContinuousRange(gpu_addr_begin, size));
    }
    const BufferId buffer_id = FindBuffer(*device_addr, size);
    channel_state->vertex_buffers[index] = Binding{
        .device_addr = *device_addr,
        .size = size,
        .buffer_id = buffer_id,
    };
}

template <class P>
void BufferCache<P>::UpdateDrawIndirect() {
    const auto update = [this](GPUVAddr gpu_addr, size_t size, Binding& binding) {
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        if (!device_addr) {
            binding = NULL_BINDING;
            return;
        }
        binding = Binding{
            .device_addr = *device_addr,
            .size = static_cast<u32>(size),
            .buffer_id = FindBuffer(*device_addr, static_cast<u32>(size)),
        };
    };
    if (current_draw_indirect->include_count) {
        update(current_draw_indirect->count_start_address, sizeof(u32),
               channel_state->count_buffer_binding);
    }
    update(current_draw_indirect->indirect_start_address, current_draw_indirect->buffer_size,
           channel_state->indirect_buffer_binding);
}

template <class P>
void BufferCache<P>::UpdateUniformBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_uniform_buffer_masks[stage], [&](u32 index) {
        Binding& binding = channel_state->uniform_buffers[stage][index];
        if (binding.buffer_id) {
            // Already updated
            return;
        }
        // Mark as dirty
        if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
            channel_state->dirty_uniform_buffers[stage] |= 1U << index;
        }
        // Resolve buffer
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
    });
}

template <class P>
void BufferCache<P>::UpdateStorageBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](u32 index) {
        // Resolve buffer
        Binding& binding = channel_state->storage_buffers[stage][index];
        if (binding.is_sparse) {
            UpdateSparseBuffer(binding.sparse_gpu_addr, binding.size);
            has_written_sparse |= ((channel_state->written_storage_buffers[stage] >> index) & 1) != 0;
            return;
        }
        const BufferId buffer_id = FindBuffer(binding.device_addr, binding.size);
        binding.buffer_id = buffer_id;
    });
}

template <class P>
void BufferCache<P>::UpdateTextureBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](u32 index) {
        TextureBufferBinding& binding = channel_state->texture_buffers[stage][index];
        if (binding.is_sparse && ((channel_state->written_texture_buffers[stage] >> index) & 1) == 0) {
            UpdateSparseBuffer(binding.sparse_gpu_addr, binding.size);
            return;
        }
        binding.is_sparse = false;
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
    });
}

template <class P>
void BufferCache<P>::UpdateTransformFeedbackBuffers() {
    if (maxwell3d->regs.transform_feedback_enabled == 0) {
        return;
    }
    for (u32 index = 0; index < NUM_TRANSFORM_FEEDBACK_BUFFERS; ++index) {
        UpdateTransformFeedbackBuffer(index);
    }
}

template <class P>
void BufferCache<P>::UpdateTransformFeedbackBuffer(u32 index) {
    const Maxwell::TransformFeedback::Buffer& binding = maxwell3d->regs.transform_feedback.buffers[index];
    const GPUVAddr gpu_addr = binding.Address() + binding.start_offset;
    u32 size = binding.size;
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    // The size register is signed: a negative size read as unsigned asks for a buffer of nearly
    // 4 GiB (Metroid Prime Remastered's Morph Ball). Keep a large binding to the range mapped
    // linearly from its start.
    if (binding.enable != 0 && device_addr &&
        (!gpu_memory->IsWithinGPUAddressRange(gpu_addr + size) || size >= 64_MiB)) {
        size = static_cast<u32>(gpu_memory->MaxContinuousRange(gpu_addr, size));
    }
    if (binding.enable == 0 || size == 0 || !device_addr) {
        channel_state->transform_feedback_buffers[index] = NULL_BINDING;
        return;
    }
    const BufferId buffer_id = FindBuffer(*device_addr, size);
    channel_state->transform_feedback_buffers[index] = Binding{
        .device_addr = *device_addr,
        .size = size,
        .buffer_id = buffer_id,
    };
}

template <class P>
void BufferCache<P>::UpdateComputeUniformBuffers() {
    ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](u32 index) {
        Binding& binding = channel_state->compute_uniform_buffers[index];
        binding = NULL_BINDING;
        const Tegra::Engines::KeplerCompute::LaunchParams& launch_desc = kepler_compute->launch_description;
        if (((launch_desc.const_buffer_enable_mask >> index) & 1) != 0) {
            const Tegra::Engines::KeplerCompute::LaunchParams::ConstBufferConfig& cbuf = launch_desc.const_buffer_config[index];
            u32 size = cbuf.size;
            const std::optional<DAddr> device_addr =
                gpu_memory->GpuToCpuAddressClamped(cbuf.Address(), size);
            if (device_addr && size != 0) {
                binding.device_addr = *device_addr;
                binding.size = size;
            }
        }
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
    });
}

template <class P>
void BufferCache<P>::UpdateComputeStorageBuffers() {
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](u32 index) {
        // Resolve buffer
        Binding& binding = channel_state->compute_storage_buffers[index];
        if (binding.is_sparse) {
            UpdateSparseBuffer(binding.sparse_gpu_addr, binding.size);
            has_written_sparse |= ((channel_state->written_compute_storage_buffers >> index) & 1) != 0;
            return;
        }
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
    });
}

template <class P>
void BufferCache<P>::UpdateComputeTextureBuffers() {
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](u32 index) {
        TextureBufferBinding& binding = channel_state->compute_texture_buffers[index];
        if (binding.is_sparse && ((channel_state->written_compute_texture_buffers >> index) & 1) == 0) {
            UpdateSparseBuffer(binding.sparse_gpu_addr, binding.size);
            return;
        }
        binding.is_sparse = false;
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
    });
}

template <class P>
void BufferCache<P>::MarkWrittenBuffer(BufferId buffer_id, DAddr device_addr, u32 size,
                                       bool tracked) {
    if (buffer_id == NULL_BUFFER_ID) {
        return;
    }
    if (!tracked) {
        untracked_gpu_writes.Add(device_addr, size);
    }
    device_memory.InvalidateNativeReadRegion(device_addr, size);
    MarkRegionAsGpuModified(device_addr, size);
    AddGpuModifiedRange(device_addr, size);
    uncommitted_gpu_modified_ranges.Add(device_addr, size);
    MarkWrittenWithoutReadback(buffer_id, device_addr, size);
}

template <class P>
void BufferCache<P>::MarkWrittenWithoutReadback(BufferId buffer_id, DAddr device_addr, u32 size) {
    if (buffer_id == NULL_BUFFER_ID) {
        return;
    }
    runtime.MarkHostWrite(slot_buffers[buffer_id]);
    MarkBufferContentChanged(slot_buffers[buffer_id], device_addr, size);
}

template <class P>
void BufferCache<P>::SetComputeWriteTracking(u32 slots) {
    compute_write_tracking_slots = std::min(slots, MAX_WRITE_TRACK_SLOTS);
    compute_write_tracking.fill(WRITE_TRACK_DISABLED);
}

template <class P>
bool BufferCache<P>::SetWriteTrackingSlot(u32 slot, DAddr device_addr, u32 texel_size) {
    // The bitmap covers the device address space, with the page offset in 16 bits
    static_assert(Core::DEVICE_PAGESIZE == (1ULL << WRITE_TRACK_PAGE_BITS));
    if (slot >= compute_write_tracking_slots || device_addr == 0 ||
        (device_addr >> 34) != 0 || !std::has_single_bit(texel_size)) {
        return false;
    }
    compute_write_tracking[slot * 2] = static_cast<u32>(device_addr >> WRITE_TRACK_PAGE_BITS);
    compute_write_tracking[slot * 2 + 1] =
        static_cast<u32>(device_addr & (Core::DEVICE_PAGESIZE - 1)) |
        (static_cast<u32>(std::countr_zero(texel_size)) << 16);
    return true;
}

template <class P>
BufferId BufferCache<P>::FindBuffer(DAddr device_addr, u32 size) {
    const u64 page = device_addr >> CACHING_PAGEBITS;
    if (device_addr == 0 || size == 0 || page >= page_table.size() ||
        size > (static_cast<u64>(page_table.size()) << CACHING_PAGEBITS) - device_addr) {
        // Bad guest buffer addresses must not index past the device page table,
        // nor create a buffer whose range extends past its last page.
        return NULL_BUFFER_ID;
    }
    FindMemo& memo = find_memos[page & (find_memos.size() - 1)];
    if (memo.page == page && memo.deletions == buffer_deletions && device_addr >= memo.begin &&
        device_addr + size <= memo.end) {
        return memo.buffer_id;
    }
    const BufferId buffer_id = page_table[page];
    if (!buffer_id) {
        return CreateBuffer(device_addr, size);
    }
    const Buffer& buffer = slot_buffers[buffer_id];
    if (buffer.IsInBounds(device_addr, size)) {
        memo = {page, buffer_deletions, buffer.CpuAddr(), buffer.CpuAddr() + buffer.SizeBytes(),
                buffer_id};
        return buffer_id;
    }
    return CreateBuffer(device_addr, size);
}

template <class P>
typename BufferCache<P>::OverlapResult BufferCache<P>::ResolveOverlaps(DAddr device_addr,
                                                                       u32 wanted_size) {
    static constexpr int STREAM_LEAP_THRESHOLD = 16;
    boost::container::small_vector<BufferId, 16> overlap_ids;
    boost::container::small_vector<BufferId, 2> cut_ids;
    DAddr begin = device_addr;
    DAddr end = device_addr + wanted_size;
    const DAddr wanted_begin = begin;
    const DAddr wanted_end = end;
    // Do not chain a >=128 MiB buffer from an earlier frame that shares at most one caching
    // page with the wanted range; download and delete it instead to prevent multi-GiB growth.
    static constexpr u64 CHAIN_LIMIT = 128_MiB;
    int stream_score = 0;
    bool has_stream_leap = false;
    auto expand_begin = [&](DAddr add_value) {
        static constexpr DAddr min_page = CACHING_PAGESIZE + Core::DEVICE_PAGESIZE;
        if (add_value > begin - min_page) {
            begin = min_page;
            device_addr = Core::DEVICE_PAGESIZE;
            return;
        }
        begin -= add_value;
        device_addr = begin - CACHING_PAGESIZE;
    };
    auto expand_end = [&](DAddr add_value) {
        static constexpr DAddr max_page = 1ULL << Tegra::MaxwellDeviceMemoryManager::AS_BITS;
        if (add_value > max_page - end) {
            end = max_page;
            return;
        }
        end += add_value;
    };
    if (begin == 0) {
        return OverlapResult{
            .ids = std::move(overlap_ids),
            .cut = std::move(cut_ids),
            .begin = begin,
            .end = end,
            .has_stream_leap = has_stream_leap,
        };
    }
    for (; device_addr >> CACHING_PAGEBITS < Common::DivCeil(end, CACHING_PAGESIZE);
         device_addr += CACHING_PAGESIZE) {
        const BufferId overlap_id = page_table[device_addr >> CACHING_PAGEBITS];
        if (!overlap_id) {
            continue;
        }
        Buffer& overlap = slot_buffers[overlap_id];
        if (overlap.IsPicked()) {
            continue;
        }
        const DAddr overlap_device_addr = overlap.CpuAddr();
        if (overlap.SizeBytes() >= CHAIN_LIMIT &&
            std::ranges::find(frame_created_buffers, overlap_id) == frame_created_buffers.end()) {
            const DAddr shared_begin = (std::max)(overlap_device_addr, wanted_begin);
            const DAddr shared_end =
                (std::min)(overlap_device_addr + overlap.SizeBytes(), wanted_end);
            if (shared_end <= shared_begin + CACHING_PAGESIZE) {
                overlap.Pick();
                cut_ids.push_back(overlap_id);
                continue;
            }
        }
        overlap_ids.push_back(overlap_id);
        overlap.Pick();
        const bool expands_left = overlap_device_addr < begin;
        if (expands_left) {
            begin = overlap_device_addr;
        }
        const DAddr overlap_end = overlap_device_addr + overlap.SizeBytes();
        const bool expands_right = overlap_end > end;
        if (overlap_end > end) {
            end = overlap_end;
        }
        stream_score += overlap.StreamScore();
        if (stream_score > STREAM_LEAP_THRESHOLD && !has_stream_leap) {
            // When this memory region has been joined a bunch of times, we assume it's being used
            // as a stream buffer. Increase the size to skip constantly recreating buffers.
            has_stream_leap = true;
            if (expands_right) {
                expand_begin(CACHING_PAGESIZE * 128);
            }
            if (expands_left) {
                expand_end(CACHING_PAGESIZE * 128);
            }
        }
    }
    return OverlapResult{
        .ids = std::move(overlap_ids),
        .cut = std::move(cut_ids),
        .begin = begin,
        .end = end,
        .has_stream_leap = has_stream_leap,
    };
}

template <class P>
void BufferCache<P>::JoinOverlap(BufferId new_buffer_id, BufferId overlap_id,
                                 bool accumulate_stream_score) {
    Buffer& new_buffer = slot_buffers[new_buffer_id];
    Buffer& overlap = slot_buffers[overlap_id];
    if (accumulate_stream_score) {
        new_buffer.IncreaseStreamScore(overlap.StreamScore() + 1);
    }
    boost::container::small_vector<BufferCopy, 10> copies;
    const size_t dst_base_offset = overlap.CpuAddr() - new_buffer.CpuAddr();
    copies.push_back(BufferCopy{
        .src_offset = 0,
        .dst_offset = dst_base_offset,
        .size = overlap.SizeBytes(),
    });
    new_buffer.MarkUsage(copies[0].dst_offset, copies[0].size);
    runtime.CopyBuffer(new_buffer, overlap, copies, true);
    DeleteBuffer(overlap_id, true);
}

template <class P>
BufferId BufferCache<P>::CreateBuffer(DAddr device_addr, u32 wanted_size) {
    DAddr device_addr_end = Common::AlignUp(device_addr + wanted_size, CACHING_PAGESIZE);
    device_addr = Common::AlignDown(device_addr, CACHING_PAGESIZE);
    wanted_size = static_cast<u32>(device_addr_end - device_addr);
    const OverlapResult overlap = ResolveOverlaps(device_addr, wanted_size);
    for (const BufferId cut_id : overlap.cut) {
        DownloadBufferMemory(slot_buffers[cut_id]);
        DeleteBuffer(cut_id);
    }
    const u32 size = static_cast<u32>(overlap.end - overlap.begin);
    const BufferId new_buffer_id = slot_buffers.insert(runtime, overlap.begin, size);
    frame_created_buffers.push_back(new_buffer_id);
    Buffer& new_buffer = slot_buffers[new_buffer_id];
    const size_t size_bytes = new_buffer.SizeBytes();
    runtime.ClearBuffer(new_buffer, 0, size_bytes, 0);
    MarkBufferContentChanged(new_buffer);
    new_buffer.MarkUsage(0, size_bytes);
    for (const BufferId overlap_id : overlap.ids) {
        JoinOverlap(new_buffer_id, overlap_id, !overlap.has_stream_leap);
    }
    Register(new_buffer_id);
    TouchBuffer(new_buffer, new_buffer_id);
    return new_buffer_id;
}

template <class P>
void BufferCache<P>::Register(BufferId buffer_id) {
    ChangeRegister<true>(buffer_id);
}

template <class P>
void BufferCache<P>::Unregister(BufferId buffer_id) {
    ChangeRegister<false>(buffer_id);
}

template <class P>
template <bool insert>
void BufferCache<P>::ChangeRegister(BufferId buffer_id) {
    Buffer& buffer = slot_buffers[buffer_id];
    const size_t size = buffer.SizeBytes();
    if (insert) {
        device_memory.RegisterFlushCacheRegion(buffer.CpuAddr(), size, CacheType::BufferCache);
        total_used_memory += Common::AlignUp(size, 1024);
        buffer.setLRUID(lru_cache.Insert(buffer_id, frame_tick));
        buffer.SetLRUTick(frame_tick);
    } else {
        total_used_memory -= Common::AlignUp(size, 1024);
        lru_cache.Free(buffer.getLRUID());
    }
    const DAddr device_addr_begin = buffer.CpuAddr();
    const DAddr device_addr_end = device_addr_begin + size;
    const u64 page_begin = device_addr_begin / CACHING_PAGESIZE;
    const u64 page_end = Common::DivCeil(device_addr_end, CACHING_PAGESIZE);
    for (u64 page = page_begin; page != page_end; ++page) {
        if constexpr (insert) {
            page_table[page] = buffer_id;
        } else {
            page_table[page] = BufferId{};
        }
    }
}

template <class P>
void BufferCache<P>::TouchBuffer(Buffer& buffer, BufferId buffer_id) noexcept {
    // A buffer already touched this frame skips the LRU pool
    if (buffer_id != NULL_BUFFER_ID && buffer.LRUTick() < frame_tick) {
        buffer.SetLRUTick(frame_tick);
        lru_cache.Touch(buffer.getLRUID(), frame_tick);
    }
}

template <class P>
bool BufferCache<P>::SynchronizeBuffer(Buffer& buffer, DAddr device_addr, u32 size) {
    // Keep ordinary uploads local; only sparse assembly needs the caller-visible copy list.
    boost::container::small_vector<BufferCopy, 4> copies;
    return SynchronizeBuffer(buffer, device_addr, size, copies);
}

template <class P>
bool BufferCache<P>::SynchronizeBuffer(Buffer& buffer, DAddr device_addr, u32 size,
                                       boost::container::small_vector<BufferCopy, 4>& copies) {
    // Rejected guest ranges bind the null buffer. Never pass their original
    // addresses to the memory tracker, whose table has the same finite bounds.
    if (buffer.SizeBytes() == 0) {
        return true;
    }
    u64 total_size_bytes = 0;
    u64 largest_copy = 0;
    DAddr buffer_start = buffer.CpuAddr();
    const auto add_upload = [&](DAddr start, DAddr end) {
        if (start == end) {
            return;
        }
        const u64 range_size = end - start;
        copies.push_back(BufferCopy{
            .src_offset = total_size_bytes,
            .dst_offset = start - buffer_start,
            .size = range_size,
        });
        total_size_bytes += range_size;
        largest_copy = std::max(largest_copy, range_size);
    };
    memory_tracker.ForEachUploadRange(device_addr, size, [&](u64 device_addr_out, u64 range_size) {
        // What the GPU wrote is newer than guest memory until it is downloaded
        DAddr upload_start = device_addr_out;
        gpu_modified_ranges.ForEachInRange(device_addr_out, range_size,
                                           [&](DAddr gpu_start, DAddr gpu_end) {
                                               add_upload(upload_start, gpu_start);
                                               upload_start = gpu_end;
                                           });
        add_upload(upload_start, device_addr_out + range_size);
    });
    if (total_size_bytes == 0) {
        return true;
    }
    const std::span<BufferCopy> copies_span(copies.data(), copies.size());
    UploadMemory(buffer, total_size_bytes, largest_copy, copies_span);
    for (const BufferCopy& copy : copies) {
        MarkBufferContentChanged(buffer, buffer_start + copy.dst_offset, copy.size);
    }
    return false;
}

template <class P>
void BufferCache<P>::UploadMemory(Buffer& buffer, u64 total_size_bytes, u64 largest_copy,
                                  std::span<BufferCopy> copies) {
    if constexpr (!IS_OPENGL) {
        if (runtime.HasReadbackReferences()) {
            for (const BufferCopy& copy : copies) {
                runtime.InvalidateReadbackReference(buffer, copy.dst_offset, copy.size);
            }
        }
    }
    if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
        MappedUploadMemory(buffer, total_size_bytes, copies);
    } else {
        ImmediateUploadMemory(buffer, largest_copy, copies);
    }
}

template <class P>
void BufferCache<P>::ImmediateUploadMemory([[maybe_unused]] Buffer& buffer,
                                           [[maybe_unused]] u64 largest_copy,
                                           [[maybe_unused]] std::span<const BufferCopy> copies) {
    if constexpr (!USE_MEMORY_MAPS_FOR_UPLOADS) {
        std::span<u8> immediate_buffer;
        for (const BufferCopy& copy : copies) {
            std::span<const u8> upload_span;
            const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
            if (IsRangeGranular(device_addr, copy.size)) {
                u8* const ptr = device_memory.GetPointer<u8>(device_addr);
                if (ptr != nullptr) {
                    upload_span = std::span(ptr, copy.size);
                }
            } else {
                if (immediate_buffer.empty()) {
                    immediate_buffer = ImmediateBuffer(largest_copy);
                }
                device_memory.ReadBlockUnsafe(device_addr, immediate_buffer.data(), copy.size);
                upload_span = immediate_buffer.subspan(0, copy.size);
            }
            buffer.ImmediateUpload(copy.dst_offset, upload_span);
        }
    }
}

template <class P>
void BufferCache<P>::MappedUploadMemory([[maybe_unused]] Buffer& buffer,
                                        [[maybe_unused]] u64 total_size_bytes,
                                        [[maybe_unused]] std::span<BufferCopy> copies) {
    if constexpr (USE_MEMORY_MAPS) {
        // Unified-memory direct CPU upload fast path (e.g. Apple Silicon StorageModeShared):
        // when the destination buffer is idle (not touched by the open submission or any
        // in-flight submission), write directly into its mapped memory and skip staging,
        // GPU DMA copies, StageAll barriers, and the extra upload command buffer.
        if constexpr (requires(Runtime& r, const Buffer& b) {
                          { r.CanDirectUpload(b) } -> std::convertible_to<bool>;
                          { b.Mapped() } -> std::convertible_to<u8*>;
                      }) {
            if (runtime.CanDirectUpload(buffer)) {
                bool in_bounds = true;
                const u64 buf_size = buffer.SizeBytes();
                gpu_written_results.clear();
                for (const BufferCopy& copy : copies) {
                    if (copy.dst_offset > buf_size || copy.size > buf_size - copy.dst_offset) {
                        in_bounds = false;
                        break;
                    }
                    const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
                    device_memory.GpuWrittenResults(device_addr, copy.size, gpu_written_results);
                }
                if (in_bounds && gpu_written_results.empty()) {
                    u8* const dst_base = buffer.Mapped();
                    for (const BufferCopy& copy : copies) {
                        const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
                        device_memory.ReadBlockUnsafe(device_addr, dst_base + copy.dst_offset,
                                                      copy.size);
                    }
                    return;
                }
            }
        }
        // A cold buffer can have hundreds of MiB to upload, which took one staging buffer of
        // that size (rounded up to a power of two). Past 64 MiB, split into 32 MiB slices so
        // uploads avoid power-of-two over-allocation without flushing the command buffer mid-draw
        // (which would drop already-recorded Vulkan index/vertex bindings and stall the GPU).
        constexpr u64 SliceThreshold = 64ULL << 20;
        constexpr u64 SliceSize = 32ULL << 20;
        if (total_size_bytes <= SliceThreshold) {
            MappedUploadSlice(buffer, total_size_bytes, copies);
            return;
        }
        std::vector<BufferCopy> slice;
        u64 slice_bytes = 0;
        const auto flush_slice = [&]() {
            if (slice.empty()) {
                return;
            }
            MappedUploadSlice(buffer, slice_bytes, slice);
            slice.clear();
            slice_bytes = 0;
        };
        for (const BufferCopy& copy : copies) {
            for (u64 done = 0; done < copy.size;) {
                const u64 size = std::min<u64>(copy.size - done, SliceSize - slice_bytes);
                slice.push_back(BufferCopy{
                    .src_offset = slice_bytes,
                    .dst_offset = copy.dst_offset + done,
                    .size = size,
                });
                slice_bytes += size;
                done += size;
                if (slice_bytes == SliceSize) {
                    flush_slice();
                }
            }
        }
        flush_slice();
    }
}

template <class P>
void BufferCache<P>::MappedUploadSlice([[maybe_unused]] Buffer& buffer,
                                       [[maybe_unused]] u64 total_size_bytes,
                                       [[maybe_unused]] std::span<BufferCopy> copies) {
    if constexpr (USE_MEMORY_MAPS) {
        Async_Buffer upload_staging = runtime.UploadStagingBuffer(total_size_bytes);
        const std::span<u8> staging_pointer = upload_staging.mapped_span;
        gpu_written_results.clear();
        for (BufferCopy& copy : copies) {
            u8* const src_pointer = staging_pointer.data() + copy.src_offset;
            const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
            device_memory.ReadBlockUnsafe(device_addr, src_pointer, copy.size);
            device_memory.GpuWrittenResults(device_addr, copy.size, gpu_written_results);

            // Apply the staging offset
            copy.src_offset += upload_staging.offset;
        }
        if (!gpu_written_results.empty()) [[unlikely]] {
            // Guest memory still holds the old value of a result the GPU already copied into
            // the buffer: upload around it.
            split_upload_copies.clear();
            for (const BufferCopy& copy : copies) {
                SplitAroundGpuWrittenResults(buffer.CpuAddr(), copy, split_upload_copies);
            }
            if (split_upload_copies.empty()) {
                return;
            }
            const std::span<BufferCopy> split_copies(split_upload_copies);
            const bool can_reorder = runtime.CanReorderUpload(buffer, split_copies);
            runtime.CopyBuffer(buffer, upload_staging.buffer, split_copies, true, can_reorder);
            return;
        }
        const bool can_reorder = runtime.CanReorderUpload(buffer, copies);
        runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true, can_reorder);
    }
}

template <class P>
void BufferCache<P>::SplitAroundGpuWrittenResults(DAddr buffer_addr, const BufferCopy& copy,
                                                  std::vector<BufferCopy>& out) const {
    const DAddr copy_begin = buffer_addr + copy.dst_offset;
    const DAddr end = copy_begin + copy.size;
    DAddr begin = copy_begin;
    const auto emit = [&](DAddr range_end) {
        if (range_end <= begin) {
            return;
        }
        out.push_back(BufferCopy{
            .src_offset = copy.src_offset + (begin - copy_begin),
            .dst_offset = copy.dst_offset + (begin - copy_begin),
            .size = static_cast<size_t>(range_end - begin),
        });
    };
    std::vector<std::pair<DAddr, u64>> holes;
    for (const auto& [addr, size] : gpu_written_results) {
        if (addr < end && begin < addr + size) {
            holes.emplace_back(addr, size);
        }
    }
    std::sort(holes.begin(), holes.end());
    for (const auto& [addr, size] : holes) {
        emit(std::min(addr, end));
        begin = std::max(begin, std::min<DAddr>(addr + size, end));
    }
    emit(end);
}

template <class P>
bool BufferCache<P>::InlineMemory(DAddr dest_address, size_t copy_size,
                                  std::span<const u8> inlined_buffer) {
    const bool is_dirty = IsRegionRegistered(dest_address, copy_size);
    if (!is_dirty) {
        return false;
    }
    DAddr aligned_start = Common::AlignDown(dest_address, DEVICE_PAGESIZE);
    DAddr aligned_end = Common::AlignUp(dest_address + copy_size, DEVICE_PAGESIZE);
    if (!IsRegionGpuModified(aligned_start, aligned_end - aligned_start)) {
        return false;
    }

    InlineMemoryImplementation(dest_address, copy_size, inlined_buffer);

    return true;
}

template <class P>
void BufferCache<P>::InlineMemoryImplementation(DAddr dest_address, size_t copy_size,
                                                std::span<const u8> inlined_buffer) {
    ClearDownload(dest_address, copy_size);
    SubtractGpuModifiedRange(dest_address, copy_size);

    BufferId buffer_id = FindBuffer(dest_address, static_cast<u32>(copy_size));
    Buffer& buffer = slot_buffers[buffer_id];
    SynchronizeBuffer(buffer, dest_address, static_cast<u32>(copy_size));

    if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
        Async_Buffer upload_staging = runtime.UploadStagingBuffer(copy_size);
        std::array copies{BufferCopy{
            .src_offset = upload_staging.offset,
            .dst_offset = buffer.Offset(dest_address),
            .size = copy_size,
        }};
        u8* const src_pointer = upload_staging.mapped_span.data();
        std::memcpy(src_pointer, inlined_buffer.data(), copy_size);
        const bool can_reorder = runtime.CanReorderUpload(buffer, copies);
        runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true, can_reorder);
    } else {
        buffer.ImmediateUpload(buffer.Offset(dest_address), inlined_buffer.first(copy_size));
    }
    MarkBufferContentChanged(buffer, dest_address, copy_size);
}

template <class P>
void BufferCache<P>::DownloadBufferMemory(Buffer& buffer) {
    DownloadBufferMemory(buffer, buffer.CpuAddr(), buffer.SizeBytes());
}

template <class P>
void BufferCache<P>::DownloadBufferMemory(Buffer& buffer, DAddr device_addr, u64 size) {
    // A CPU read may span several cached buffers. Only consume this buffer's
    // dirty pages here: the next buffer must retain its own pending download.
    const DAddr download_begin = std::max(device_addr, buffer.CpuAddr());
    const DAddr download_end = std::min(device_addr + size,
                                      buffer.CpuAddr() + buffer.SizeBytes());
    if (download_begin >= download_end) {
        return;
    }
    device_addr = download_begin;
    size = download_end - download_begin;
    // Clear the lock-free page filter strictly after guest RAM receives the readback.
    SCOPE_EXIT {
        ClearGpuModifiedPages(device_addr, size);
    };
    boost::container::small_vector<BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    u64 largest_copy = 0;
    memory_tracker.ForEachDownloadRangeAndClear(
        device_addr, size, [&](u64 device_addr_out, u64 range_size) {
            const DAddr buffer_addr = buffer.CpuAddr();
            const auto add_download = [&](DAddr start, DAddr end) {
                const u64 new_offset = start - buffer_addr;
                const u64 new_size = end - start;
                copies.push_back(BufferCopy{
                    .src_offset = new_offset,
                    .dst_offset = total_size_bytes,
                    .size = new_size,
                });
                // Align up to avoid cache conflicts
                constexpr u64 align = 64ULL;
                constexpr u64 mask = ~(align - 1ULL);
                total_size_bytes += (new_size + align - 1) & mask;
                largest_copy = std::max(largest_copy, new_size);
            };

            gpu_modified_ranges.ForEachInRange(device_addr_out, range_size, add_download);
            ClearDownload(device_addr_out, range_size);
            // Only subtract from gpu_modified_ranges here; the SCOPE_EXIT above clears
            // the lock-free gpu_modified_pages filter strictly after guest RAM receives
            // the readback, so concurrent threads keep taking buffer_cache.mutex.
            gpu_modified_ranges.Subtract(device_addr_out, range_size);
        });
    if (total_size_bytes == 0) {
        return;
    }

    if constexpr (USE_MEMORY_MAPS) {
        // Unified-memory direct CPU readback fast path: wait only for the buffer's
        // last GPU tick (without flushing or breaking an open render pass if the write
        // was in an earlier submission) and copy directly out of StorageModeShared RAM.
        if constexpr (requires(Runtime& r, const Buffer& b) {
                          { r.CanDirectDownload(b) } -> std::convertible_to<bool>;
                          { b.Mapped() } -> std::convertible_to<u8*>;
                          { b.LastUsageTick() } -> std::convertible_to<u64>;
                          { b.LastGpuCopyTick() } -> std::convertible_to<u64>;
                          r.WaitForTick(u64{});
                      }) {
            if (runtime.CanDirectDownload(buffer)) {
                const u64 buf_size = buffer.SizeBytes();
                bool in_bounds = true;
                for (const BufferCopy& copy : copies) {
                    if (copy.src_offset > buf_size || copy.size > buf_size - copy.src_offset) {
                        in_bounds = false;
                        break;
                    }
                }
                if (in_bounds) {
                    const u64 raw_tick =
                        std::max(buffer.LastUsageTick(), buffer.LastGpuCopyTick());
                    if (raw_tick != 0) {
                        const u64 sync_tick = std::min(raw_tick + 1, runtime.CurrentTick());
                        runtime.WaitForTick(sync_tick);
                    } else {
                        runtime.Finish();
                    }
                    const u8* const src_base = buffer.Mapped();
                    for (const BufferCopy& copy : copies) {
                        const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
                        device_memory.WriteBlockForGpuReadback(
                            copy_device_addr, src_base + copy.src_offset, copy.size);
                    }
                    return;
                }
            }
        }
        // Preserve the existing one-submit path for ordinary readbacks. A request
        // above this size otherwise rounds up to a 128 MiB (or larger) allocation.
        static constexpr u64 MAX_SINGLE_READBACK_BYTES = 64_MiB;
        if (total_size_bytes <= MAX_SINGLE_READBACK_BYTES) {
            // Preserve the single submission and single wait for small readbacks.
            Async_Buffer download_staging = runtime.DownloadStagingBuffer(total_size_bytes);
            const u8* const mapped_memory = download_staging.mapped_span.data();
            for (BufferCopy& copy : copies) {
                copy.dst_offset += download_staging.offset;
                buffer.MarkUsage(copy.src_offset, copy.size);
            }
            runtime.CopyBuffer(download_staging.buffer, buffer, copies, true);
            runtime.Finish();
            for (const BufferCopy& copy : copies) {
                const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
                const u64 dst_offset = copy.dst_offset - download_staging.offset;
                device_memory.WriteBlockUnsafe(copy_device_addr, mapped_memory + dst_offset,
                                               copy.size);
            }
        } else {
            // Large synchronous downloads previously reserved one giant staging
            // buffer. Pack transfers into two alternating 8 MiB slices instead.
            // Do not publish or reuse either slice before both GPU copies finish.
            static constexpr u64 SLICE_BYTES = 8_MiB;
            struct HostCopy {
                DAddr address;
                u64 offset;
                u64 size;
            };
            struct Slice {
                std::vector<BufferCopy> transfers;
                std::vector<HostCopy> host_copies;
                std::optional<Async_Buffer> staging;
                u64 used = 0;
            };
            std::array<Slice, 2> slices;
            size_t submitted = 0;

            const auto publish_slices = [&] {
                runtime.Finish();
                for (size_t i = 0; i < submitted; ++i) {
                    Slice& slice = slices[i];
                    for (const HostCopy& copy : slice.host_copies) {
                        device_memory.WriteBlockUnsafe(
                            copy.address, slice.staging->mapped_span.data() + copy.offset,
                            copy.size);
                    }
                    // OpenGL download staging has no implicit fence and otherwise
                    // becomes reusable before the second GPU copy completes.
                    // Both backends must hold each slice until Finish and host copy.
                    runtime.FreeDeferredStagingBuffer(*slice.staging);
                    slice.staging.reset();
                    slice.transfers.clear();
                    slice.host_copies.clear();
                    slice.used = 0;
                }
                submitted = 0;
            };
            const auto submit_slice = [&] {
                Slice& slice = slices[submitted];
                slice.staging = runtime.DownloadStagingBuffer(slice.used, true);
                for (BufferCopy& transfer : slice.transfers) {
                    transfer.dst_offset += slice.staging->offset;
                }
                runtime.CopyBuffer(slice.staging->buffer, buffer, slice.transfers, true);
                if (++submitted == slices.size()) {
                    publish_slices();
                }
            };

            for (const BufferCopy& copy : copies) {
                buffer.MarkUsage(copy.src_offset, copy.size);
                for (u64 copied = 0; copied < copy.size;) {
                    Slice& slice = slices[submitted];
                    const u64 aligned = Common::AlignUp(slice.used, 64ULL);
                    if (aligned == SLICE_BYTES) {
                        submit_slice();
                        continue;
                    }
                    const u64 size = std::min(copy.size - copied, SLICE_BYTES - aligned);
                    slice.transfers.push_back(BufferCopy{
                        .src_offset = copy.src_offset + copied,
                        .dst_offset = aligned,
                        .size = size,
                    });
                    slice.host_copies.push_back(HostCopy{
                        .address = buffer.CpuAddr() + copy.src_offset + copied,
                        .offset = aligned,
                        .size = size,
                    });
                    slice.used = aligned + size;
                    copied += size;
                    if (slice.used == SLICE_BYTES) {
                        submit_slice();
                    }
                }
            }
            if (slices[submitted].used != 0) {
                submit_slice();
            }
            if (submitted != 0) {
                publish_slices();
            }
        }
    } else {
        const std::span<u8> immediate_buffer = ImmediateBuffer(largest_copy);
        for (const BufferCopy& copy : copies) {
            buffer.ImmediateDownload(copy.src_offset, immediate_buffer.subspan(0, copy.size));
            const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
            device_memory.WriteBlockUnsafe(copy_device_addr, immediate_buffer.data(), copy.size);
        }
    }
}

template <class P>
void BufferCache<P>::DeleteBuffer(BufferId buffer_id, bool do_not_mark) {
    ++buffer_deletions;
    bool dirty_index{false};
    boost::container::small_vector<u64, NUM_VERTEX_BUFFERS> dirty_vertex_buffers;
    const auto scalar_replace = [buffer_id](Binding& binding) {
        if (binding.buffer_id == buffer_id) {
            binding.buffer_id = BufferId{};
        }
    };
    const auto replace = [scalar_replace](std::span<Binding> bindings) {
        std::ranges::for_each(bindings, scalar_replace);
    };

    if (channel_state->index_buffer.buffer_id == buffer_id) {
        channel_state->index_buffer.buffer_id = BufferId{};
        dirty_index = true;
    }
    for (SparseBuffer& sparse : sparse_buffers) {
        for (SparseBufferPart& part : sparse.parts) {
            if (part.buffer_id == buffer_id) {
                // It is found again before the part is read
                part.buffer_id = BufferId{};
            }
        }
    }

    for (u32 index = 0; index < channel_state->vertex_buffers.size(); index++) {
        Binding& binding = channel_state->vertex_buffers[index];
        if (binding.buffer_id == buffer_id) {
            binding.buffer_id = BufferId{};
            dirty_vertex_buffers.push_back(index);
        }
    }
    std::ranges::for_each(channel_state->uniform_buffers, replace);
    std::ranges::for_each(channel_state->storage_buffers, replace);
    replace(channel_state->transform_feedback_buffers);
    replace(channel_state->compute_uniform_buffers);
    replace(channel_state->compute_storage_buffers);

    // Mark the whole buffer as CPU written to stop tracking CPU writes
    if (!do_not_mark) {
        Buffer& buffer = slot_buffers[buffer_id];
        memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddr(), buffer.SizeBytes());
    }

    Unregister(buffer_id);
    delayed_destruction_ring.Push(std::move(slot_buffers[buffer_id]));
    slot_buffers.erase(buffer_id);

    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        channel_state->dirty_uniform_buffers.fill(~u32{0});
        channel_state->uniform_buffer_binding_sizes.fill({});
    }

    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (dirty_index) {
        flags[Dirty::IndexBuffer] = true;
    }

    if (dirty_vertex_buffers.size() > 0) {
        flags[Dirty::VertexBuffers] = true;
        for (u64 index : dirty_vertex_buffers) {
            flags[Dirty::VertexBuffer0 + index] = true;
        }
    }
    channel_state->has_deleted_buffers = true;
    ++deleted_buffers_epoch;
}

template <class P>
Binding BufferCache<P>::StorageBufferBinding(GPUVAddr ssbo_addr, u32 cbuf_index,
                                             u32 cbuf_offset, bool is_written) const {
    const GPUVAddr gpu_addr = gpu_memory->Read<u64>(ssbo_addr);
    // The NVN driver buffer (index 0) is known to pack the SSBO address followed by its size,
    // in the range the shader recompiler biases towards. Elsewhere in that buffer the next word
    // is unrelated data: a game kept a 1 there, and its compute shader then wrote past the bound
    // range, over the buffers placed after it.
    static constexpr u32 NVN_SSBO_BEGIN = 0x110;
    static constexpr u32 NVN_SSBO_END = 0x610;
    const bool is_nvn_descriptor =
        cbuf_index == 0 && cbuf_offset >= NVN_SSBO_BEGIN && cbuf_offset < NVN_SSBO_END;
    const u32 declared_size = is_nvn_descriptor ? gpu_memory->Read<u32>(ssbo_addr + 8) : 0;
    const auto requested_size = [&]() {
        if (declared_size != 0) {
            return declared_size;
        }
        // Other titles (notably Doom Eternal) may use STG/LDG on buffer addresses in custom defined
        // cbufs, which do not store the sizes adjacent to the addresses, so use the fully
        // mapped buffer size for now.
        const u32 memory_layout_size = static_cast<u32>(gpu_memory->GetMemoryLayoutSize(gpu_addr));
        return std::min(memory_layout_size, static_cast<u32>(8_MiB));
    }();
    // A physical discontinuity is not necessarily the end of the guest buffer. Keep the
    // contiguous prefix for the linear path, then assemble later mapped pages below.
    const u32 size = static_cast<u32>(gpu_memory->MaxContinuousRange(gpu_addr, requested_size));
    // Alignment only applies to the offset of the buffer
    const u32 alignment = runtime.GetStorageBufferAlignment();
    const GPUVAddr aligned_gpu_addr = Common::AlignDown(gpu_addr, alignment);
    const u32 aligned_size = static_cast<u32>(gpu_addr - aligned_gpu_addr) + size;

    const std::optional<DAddr> aligned_device_addr = gpu_memory->GpuToCpuAddress(aligned_gpu_addr);
    if (requested_size != 0 && size != requested_size) {
        // A sparse allocation can start with an unmapped page. Its later pages still have to
        // be accessible from the descriptor's original base; the assembled buffer supplies
        // zeros for holes. Resolve this before rejecting an unmapped linear buffer.
        if (const std::optional<std::pair<GPUVAddr, std::size_t>> region = gpu_memory->GetSparseRegion(aligned_gpu_addr)) {
            const u64 region_size = region->first + region->second - aligned_gpu_addr;
            const u64 wanted_size = (gpu_addr - aligned_gpu_addr) + u64{requested_size};
            const u32 sparse_size = static_cast<u32>(std::min(region_size, wanted_size));
            if (size == 0) {
                const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> ranges = gpu_memory->GetSubmappedRange(aligned_gpu_addr, sparse_size);

                // A wholly unmapped descriptor has no bytes to assemble. In particular, do
                // not bind an offset beyond a sparse buffer's last resident page.
                if (ranges.empty()) {
                    return NULL_BINDING;
                }
            }
            return Binding{
                .device_addr = aligned_device_addr.value_or(0),
                .size = sparse_size,
                .buffer_id = BufferId{},
                .sparse_gpu_addr = aligned_gpu_addr,
                .is_sparse = true,
            };
        }
        // Ordinary mappings can also span physically disjoint pages, without a sparse
        // reservation. Assemble their mapped prefix, stopping at the first guest hole so
        // an oversized descriptor cannot expose a separate allocation beyond that hole.
        // An estimated size is not proof that a shader only writes the first physical
        // segment. Keep later valid GPU pages accessible for both reads and writes.
        const u64 wanted_size = (gpu_addr - aligned_gpu_addr) + u64{requested_size};
        if (aligned_device_addr && wanted_size <= std::numeric_limits<u32>::max()) {
            const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> ranges = gpu_memory->GetSubmappedRange(aligned_gpu_addr, wanted_size);
            u64 mapped_size = 0;
            for (const auto& [part_addr, part_size] : ranges) {
                if (part_addr != aligned_gpu_addr + mapped_size) {
                    break;
                }
                mapped_size += part_size;
            }
            if (mapped_size > aligned_size) {
                return Binding{
                    .device_addr = *aligned_device_addr,
                    .size = static_cast<u32>(mapped_size),
                    .buffer_id = BufferId{},
                    .sparse_gpu_addr = aligned_gpu_addr,
                    .is_sparse = true,
                };
            }
        }
    }
    if (!aligned_device_addr || size == 0) {
        if (gpu_addr == 0 && requested_size == 0) {
            const u64 occurrence = empty_storage_warnings.Observe(
                {ssbo_addr, cbuf_index, cbuf_offset, is_written});
            if (occurrence != 0) {
                LOG_WARNING(HW_GPU,
                            "Empty storage buffer: cbuf={}, offset={:#x}, descriptor={:#x}, "
                            "written={}, occurrence={} (identical repeats are throttled)",
                            cbuf_index, cbuf_offset, ssbo_addr, is_written, occurrence);
            }
        } else {
            LOG_WARNING(HW_GPU,
                        "Failed to find storage buffer: cbuf={}, offset={:#x}, descriptor={:#x}, "
                        "address={:#x}, requested={}, contiguous={}",
                        cbuf_index, cbuf_offset, ssbo_addr, gpu_addr, requested_size, size);
        }
        return NULL_BINDING;
    }
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    ASSERT_MSG(device_addr, "Unaligned storage buffer address not found for cbuf index {}",
               cbuf_index);
    // The end address used for size calculation does not need to be aligned
    const DAddr cpu_end = Common::AlignUp(*device_addr + size, Core::DEVICE_PAGESIZE);

    return Binding{
        .device_addr = *aligned_device_addr,
        .size = is_written ? aligned_size : static_cast<u32>(cpu_end - *aligned_device_addr),
        .buffer_id = BufferId{},
    };
}

template <class P>
typename BufferCache<P>::SparseBuffer& BufferCache<P>::FindSparseBuffer(GPUVAddr gpu_addr,
                                                                       u32 size) {
    const typename std::vector<SparseBuffer>::iterator it = std::ranges::find_if(sparse_buffers, [&](const SparseBuffer& sparse) {
        return sparse.gpu_memory == gpu_memory && sparse.gpu_addr <= gpu_addr &&
               gpu_addr + size <= sparse.gpu_addr + sparse.size;
    });
    if (it != sparse_buffers.end()) {
        return *it;
    }
    // Cover the whole sparse allocation, its ranges are bound with many sizes
    GPUVAddr begin = gpu_addr;
    u64 total_size = size;
    if (const std::optional<std::pair<GPUVAddr, std::size_t>> region = gpu_memory->GetSparseRegion(gpu_addr)) {
        const GPUVAddr region_end = region->first + region->second;
        if (gpu_addr + size <= region_end && region->second <= std::numeric_limits<u32>::max()) {
            begin = region->first;
            total_size = region->second;
        }
    }
    return sparse_buffers.emplace_back(SparseBuffer{
        .gpu_memory = gpu_memory,
        .gpu_addr = begin,
        .size = static_cast<u32>(total_size),
        .capacity = 0,
        .buffer_id = {},
        .mapping_generation = ~u64{},
        .frame_tick = frame_tick,
        .parts = {},
    });
}

template <class P>
void BufferCache<P>::ResizeSparseBuffer(SparseBuffer& sparse, u32 capacity) {
    if (sparse.buffer_id) {
        delayed_destruction_ring.Push(std::move(slot_buffers[sparse.buffer_id]));
        slot_buffers.erase(sparse.buffer_id);
    }
    sparse.buffer_id = slot_buffers.insert(runtime, DAddr{}, capacity);
    sparse.capacity = capacity;
    // What is not mapped reads as zero
    runtime.ClearBuffer(slot_buffers[sparse.buffer_id], 0, capacity, 0);
    for (SparseBufferPart& part : sparse.parts) {
        part.content_version = 0;
    }
}

template <class P>
void BufferCache<P>::UpdateSparseBuffer(GPUVAddr gpu_addr, u32 size) {
    // Host memory is committed in steps as the guest maps more of the range
    static constexpr u64 CAPACITY_STEP = 16_MiB;

    SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    sparse.frame_tick = frame_tick;
    sparse.bind_tick = sparse_bind_tick;
    has_bound_sparse = true;

    const u64 mapping_generation = gpu_memory->MappingGeneration();
    if (sparse.mapping_generation != mapping_generation) {
        sparse.mapping_generation = mapping_generation;
        const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> ranges = gpu_memory->GetSubmappedRange(sparse.gpu_addr, sparse.size);
        std::vector<SparseBufferPart> parts;
        parts.reserve(ranges.size());
        u64 extent = 0;
        // GetSubmappedRange and parts are ordered by guest address. Match them in one pass.
        typename std::vector<SparseBufferPart>::iterator old = sparse.parts.begin();
        const auto clear_old_part = [&](const SparseBufferPart& part) {
            if (sparse.buffer_id && part.offset < sparse.capacity) {
                runtime.ClearBuffer(slot_buffers[sparse.buffer_id], part.offset,
                                    std::min(part.size, sparse.capacity - part.offset), 0);
            }
        };
        for (const auto& [part_addr, part_size] : ranges) {
            const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(part_addr);
            if (!device_addr || part_size == 0) {
                continue;
            }
            SparseBufferPart part{
                .device_addr = *device_addr,
                .size = static_cast<u32>(part_size),
                .offset = static_cast<u32>(part_addr - sparse.gpu_addr),
                .buffer_id = {},
                .content_version = 0,
            };
            while (old != sparse.parts.end() && old->offset < part.offset) {
                clear_old_part(*old++);
            }
            if (old != sparse.parts.end() && old->offset == part.offset) {
                if (old->device_addr == part.device_addr && old->size == part.size) {
                    part.content_version = old->content_version;
                    part.buffer_id = old->buffer_id;
                } else {
                    clear_old_part(*old);
                }
                ++old;
            }
            extent = std::max(extent, u64{part.offset} + part.size);
            parts.push_back(part);
        }
        while (old != sparse.parts.end()) {
            clear_old_part(*old++);
        }
        sparse.parts = std::move(parts);

        const u64 capacity = std::min<u64>(
            sparse.size, Common::AlignUp(std::max<u64>(extent, 1), CAPACITY_STEP));
        if (capacity > sparse.capacity) {
            ResizeSparseBuffer(sparse, static_cast<u32>(capacity));
        }
    }
    for (SparseBufferPart& part : sparse.parts) {
        ResolveSparseBufferPart(part);
    }
}

template <class P>
void BufferCache<P>::ResolveSparseBufferPart(SparseBufferPart& part) {
    if (!part.buffer_id) {
        part.buffer_id = FindBuffer(part.device_addr, part.size);
    }
    // Do not clear on part removal: false means this buffer has never been referenced.
    // A merged/recreated buffer starts false and is registered when the part is resolved.
    slot_buffers[part.buffer_id].has_sparse_references = true;
}

template <class P>
typename BufferCache<P>::SparseBinding BufferCache<P>::GetSparseBinding(GPUVAddr gpu_addr,
                                                                       u32 size) {
    const SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    const u32 offset = static_cast<u32>(gpu_addr - sparse.gpu_addr);
    ASSERT(offset < sparse.capacity);
    return SparseBinding{
        .buffer_id = sparse.buffer_id,
        .offset = offset,
        .size = std::min(size, sparse.capacity - offset),
    };
}

template <class P>
typename BufferCache<P>::SparseBinding BufferCache<P>::SynchronizeSparseBuffer(GPUVAddr gpu_addr,
                                                                              u32 size) {
    const SparseBuffer& cached = FindSparseBuffer(gpu_addr, size);
    if (!cached.buffer_id || cached.mapping_generation != gpu_memory->MappingGeneration()) {
        // Index bindings can survive a mapping change without any register becoming dirty.
        UpdateSparseBuffer(gpu_addr, size);
    }
    SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    sparse.frame_tick = frame_tick;
    // Finding the buffer of a part can delete the buffer of another one
    while (std::ranges::any_of(sparse.parts, [](const SparseBufferPart& part) {
        return !part.buffer_id;
    })) {
        for (SparseBufferPart& part : sparse.parts) {
            ResolveSparseBufferPart(part);
        }
    }
    Buffer& buffer = slot_buffers[sparse.buffer_id];
    boost::container::small_vector<BufferCopy, 4> uploads;
    boost::container::small_vector<BufferCopy, 4> copies;
    for (SparseBufferPart& part : sparse.parts) {
        Buffer& source = slot_buffers[part.buffer_id];
        TouchBuffer(source, part.buffer_id);
        // Anything but the uploads done here leaves the whole part to copy
        const bool is_stale = source.content_version != part.content_version;
        uploads.clear();
        SynchronizeBuffer(source, part.device_addr, part.size, uploads);
        part.content_version = source.content_version;

        const u64 source_offset = source.Offset(part.device_addr);
        copies.clear();
        if (is_stale) {
            copies.push_back(BufferCopy{
                .src_offset = source_offset,
                .dst_offset = part.offset,
                .size = part.size,
            });
        } else {
            for (const BufferCopy& upload : uploads) {
                const u64 begin = std::max<u64>(upload.dst_offset, source_offset);
                const u64 end =
                    std::min<u64>(upload.dst_offset + upload.size, source_offset + part.size);
                if (begin >= end) {
                    continue;
                }
                copies.push_back(BufferCopy{
                    .src_offset = begin,
                    .dst_offset = part.offset + (begin - source_offset),
                    .size = end - begin,
                });
            }
        }
        if (!copies.empty()) {
            for (const BufferCopy& copy : copies) {
                source.MarkUsage(copy.src_offset, copy.size);
            }
            runtime.CopyBuffer(buffer, source, copies, true);
        }
    }
    return GetSparseBinding(gpu_addr, size);
}

template <class P>
GPUVAddr BufferCache<P>::FindSparseAlias(const Binding& binding, bool is_written) const {
    // Reads only have to go through the assembled buffer when it is being written
    if (!has_bound_sparse || (!is_written && !has_written_sparse)) {
        return 0;
    }
    for (const SparseBuffer& sparse : sparse_buffers) {
        if (sparse.bind_tick != sparse_bind_tick || sparse.gpu_memory != gpu_memory) {
            continue;
        }
        for (const SparseBufferPart& part : sparse.parts) {
            if (part.device_addr <= binding.device_addr &&
                binding.device_addr + binding.size <= part.device_addr + part.size) {
                return sparse.gpu_addr + part.offset + (binding.device_addr - part.device_addr);
            }
        }
    }
    return 0;
}

template <class P>
void BufferCache<P>::MarkSparseWrite(GPUVAddr gpu_addr, u32 size) {
    // Several writable descriptors can bind the same region of one assembled buffer.
    if (std::ranges::find(sparse_writes, std::pair{gpu_addr, size}) != sparse_writes.end()) {
        return;
    }
    sparse_writes.emplace_back(gpu_addr, size);
    const SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    runtime.MarkHostWrite(slot_buffers[sparse.buffer_id]);
    const u64 begin = gpu_addr - sparse.gpu_addr;
    const u64 end = begin + size;
    for (const SparseBufferPart& part : sparse.parts) {
        const u64 write_begin = std::max<u64>(part.offset, begin);
        const u64 write_end = std::min<u64>(u64{part.offset} + part.size, end);
        if (write_begin >= write_end) {
            continue;
        }
        // The canonical buffer receives the bytes after the draw or dispatch is recorded.
        const DAddr device_addr = part.device_addr + (write_begin - part.offset);
        const u64 write_size = write_end - write_begin;
        device_memory.InvalidateNativeReadRegion(device_addr, write_size);
        MarkRegionAsGpuModified(device_addr, write_size);
        AddGpuModifiedRange(device_addr, write_size);
        uncommitted_gpu_modified_ranges.Add(device_addr, write_size);
        untracked_gpu_writes.Add(device_addr, write_size);
    }
}

template <class P>
void BufferCache<P>::CopySparseWrites() {
    if (sparse_writes.empty()) {
        return;
    }
    std::ranges::sort(sparse_writes);
    boost::container::small_vector<BufferCopy, 4> copies;
    for (size_t index = 0; index < sparse_writes.size();) {
        const auto [gpu_addr, size] = sparse_writes[index++];
        SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
        if (!sparse.buffer_id) {
            continue;
        }
        // Merge overlapping or adjacent writes only within this assembled buffer.
        GPUVAddr write_end = gpu_addr + size;
        while (index < sparse_writes.size()) {
            const auto [next_addr, next_size] = sparse_writes[index];
            if (next_addr > write_end || next_addr < sparse.gpu_addr ||
                next_addr + next_size > sparse.gpu_addr + sparse.size) {
                break;
            }
            write_end = std::max(write_end, next_addr + next_size);
            ++index;
        }
        while (std::ranges::any_of(sparse.parts, [](const SparseBufferPart& part) {
            return !part.buffer_id;
        })) {
            for (SparseBufferPart& part : sparse.parts) {
                ResolveSparseBufferPart(part);
            }
        }
        const u64 begin = gpu_addr - sparse.gpu_addr;
        const u64 end = write_end - sparse.gpu_addr;
        for (const SparseBufferPart& part : sparse.parts) {
            const u64 copy_begin = std::max<u64>(part.offset, begin);
            const u64 copy_end = std::min<u64>(u64{part.offset} + part.size, end);
            if (copy_begin >= copy_end) {
                continue;
            }
            Buffer& dest = slot_buffers[part.buffer_id];
            copies.clear();
            copies.push_back(BufferCopy{
                .src_offset = copy_begin,
                .dst_offset = dest.Offset(part.device_addr) + (copy_begin - part.offset),
                .size = copy_end - copy_begin,
            });
            dest.MarkUsage(copies.front().dst_offset, copies.front().size);
            runtime.CopyBuffer(dest, slot_buffers[sparse.buffer_id], copies, true);
            MarkBufferContentChanged(dest, dest.CpuAddr() + copies.front().dst_offset,
                                     copies.front().size);
        }
        // A canonical buffer can back several parts, so publish their final versions after all
        // copies. Other assembled buffers retain their old versions and will refresh on use.
        for (SparseBufferPart& part : sparse.parts) {
            if (part.offset < end && begin < u64{part.offset} + part.size) {
                part.content_version = slot_buffers[part.buffer_id].content_version;
            }
        }
    }
    sparse_writes.clear();
}

template <class P>
void BufferCache<P>::RemoveUnusedSparseBuffers() {
    static constexpr u64 TICKS_TO_REMOVE = 600;

    std::erase_if(sparse_buffers, [this](SparseBuffer& sparse) {
        if (sparse.frame_tick + TICKS_TO_REMOVE > frame_tick) {
            return false;
        }
        if (sparse.buffer_id) {
            delayed_destruction_ring.Push(std::move(slot_buffers[sparse.buffer_id]));
            slot_buffers.erase(sparse.buffer_id);
        }
        return true;
    });
}

template <class P>
TextureBufferBinding BufferCache<P>::GetTextureBufferBinding(GPUVAddr gpu_addr, u32 size,
                                                             PixelFormat format) {
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    TextureBufferBinding binding;
    if (!device_addr || size == 0) {
        binding.device_addr = 0;
        binding.size = 0;
        binding.buffer_id = NULL_BUFFER_ID;
        binding.format = PixelFormat::Invalid;
    } else {
        binding.device_addr = *device_addr;
        binding.size = size;
        binding.buffer_id = BufferId{};
        binding.format = format;
        if (!gpu_memory->IsContinuousRange(gpu_addr, size)) {
            binding.sparse_gpu_addr = gpu_addr;
            binding.is_sparse = true;
        }
    }
    return binding;
}

template <class P>
std::span<const u8> BufferCache<P>::ImmediateBufferWithData(DAddr device_addr, size_t size) {
    u8* const base_pointer = device_memory.GetPointer<u8>(device_addr);
    if (IsRangeGranular(device_addr, size) ||
        base_pointer + size == device_memory.GetPointer<u8>(device_addr + size)) {
        return std::span(base_pointer, size);
    } else {
        const std::span<u8> span = ImmediateBuffer(size);
        device_memory.ReadBlockUnsafe(device_addr, span.data(), size);
        return span;
    }
}

template <class P>
std::span<u8> BufferCache<P>::ImmediateBuffer(size_t wanted_capacity) {
    immediate_buffer_alloc.resize_destructive(wanted_capacity);
    return std::span<u8>(immediate_buffer_alloc.data(), wanted_capacity);
}

template <class P>
bool BufferCache<P>::HasFastUniformBufferBound(size_t stage, u32 binding_index) const noexcept {
    if constexpr (IS_OPENGL) {
        return ((channel_state->fast_bound_uniform_buffers[stage] >> binding_index) & 1) != 0;
    } else {
        // Only OpenGL has fast uniform buffers
        return false;
    }
}

template <class P>
std::pair<typename BufferCache<P>::Buffer*, u32> BufferCache<P>::GetDrawIndirectCount() {
    Buffer& buffer = slot_buffers[channel_state->count_buffer_binding.buffer_id];
    return std::make_pair(&buffer, buffer.Offset(channel_state->count_buffer_binding.device_addr));
}

template <class P>
std::pair<typename BufferCache<P>::Buffer*, u32> BufferCache<P>::GetDrawIndirectBuffer() {
    Buffer& buffer = slot_buffers[channel_state->indirect_buffer_binding.buffer_id];
    return std::make_pair(&buffer,
                          buffer.Offset(channel_state->indirect_buffer_binding.device_addr));
}
} // namespace VideoCommon
