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

#include "common/range_sets.inc"
#include <chrono> // TEMP
#include <cstdlib> // TEMP
#include <string> // TEMP
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/scope_exit.h"
#include "yuzu_common/assert_format.h"
#include "yuzu_video_core/buffer_cache/buffer_cache_base.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/rare_readbacks.h"
#include "yuzu_video_core/switch2.h"
#include "video_settings.h"

namespace VideoCommon {
using Core::DEVICE_PAGESIZE;

// TEMP: write tracking verification (NXEMU_TRACK_VERIFY)
inline uint64_t temp_compute_label{};
inline int TempTrackVerifyMode() {
    static const int mode = std::getenv("NXEMU_TRACK_VERIFY") ? std::atoi(std::getenv("NXEMU_TRACK_VERIFY")) : 0;
    return mode;
}
inline bool TempTrackVerify() {
    return TempTrackVerifyMode() != 0;
}
struct TempTrackBind {
    uint64_t addr, size, label, slot;
};
inline std::array<TempTrackBind, 8192> temp_track_ring{};
inline size_t temp_track_pos{};
inline void TempTrackRecord(uint64_t addr, uint64_t size, uint64_t slot) {
    if (TempTrackVerify()) {
        temp_track_ring[temp_track_pos++ % temp_track_ring.size()] = {addr, size, temp_compute_label, slot};
    }
}

inline bool SkipsWriteTracking(bool untracked_writes_only) {
    return untracked_writes_only && Settings::IsUntrackedStoreReadbackSkipped();
}

template <class P>
BufferCache<P>::BufferCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, Runtime& runtime_,
                            Coherence::Manager& coherence_manager_,
                            Coherence::ManagerMode coherence_mode_)
    : runtime{runtime_}, device_memory{device_memory_}, coherence_manager{coherence_manager_},
      coherence_mode{coherence_mode_}, memory_tracker{device_memory} {
    coherence_manager.SetBufferGpuModifiedOnPages([this](DAddr addr, uint64_t size, int32_t delta) {
        if (delta < 0) {
            memory_tracker.UnmarkRegionAsGpuModified(addr, size);
            if (queue_count_releases) {
                device_memory.QueueGpuModifiedRelease(addr, size);
                return;
            }
        }
        device_memory.UpdatePagesGpuModifiedCount(addr, size, delta);
    });
    // Ensure the first slot is used for the null buffer
    void(slot_buffers.insert(runtime, NullBufferParams{}));
    inline_buffer_id = NULL_BUFFER_ID;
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

    if (!runtime.CanReportMemoryUsage()) {
        minimum_memory = DEFAULT_EXPECTED_MEMORY;
        critical_memory = DEFAULT_CRITICAL_MEMORY;
        return;
    }

    const int64_t device_local_memory = static_cast<int64_t>(runtime.GetDeviceLocalMemory());
    const int64_t min_spacing_expected = device_local_memory - 1_GiB;
    const int64_t min_spacing_critical = device_local_memory - 512_MiB;
    const int64_t mem_threshold = std::min(device_local_memory, TARGET_THRESHOLD);
    const int64_t min_vacancy_expected = (6 * mem_threshold) / 10;
    const int64_t min_vacancy_critical = (2 * mem_threshold) / 10;
    minimum_memory = static_cast<uint64_t>(
        std::max(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                 DEFAULT_EXPECTED_MEMORY));
    critical_memory = static_cast<uint64_t>(
        std::max(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                 DEFAULT_CRITICAL_MEMORY));
}

template <class P>
BufferCache<P>::~BufferCache() {
    coherence_manager.SetBufferGpuModifiedOnPages({});
}

template <class P>
void BufferCache<P>::RunGarbageCollector() {
    const bool aggressive_gc = total_used_memory >= critical_memory;
    const uint64_t ticks_to_destroy = aggressive_gc ? 60 : 120;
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
    VideoCommon::RareReadbacks::TickFrame();
    // Homebrew console apps don't create or bind any channels, so this will be nullptr.
    if (!channel_state) {
        return;
    }
    runtime.TickFrame(slot_buffers);
    frame_created_buffers.clear();

    // Calculate hits and shots and move hit bits to the right
    const uint32_t hits = std::reduce(channel_state->uniform_cache_hits.begin(),
                                 channel_state->uniform_cache_hits.end());
    const uint32_t shots = std::reduce(channel_state->uniform_cache_shots.begin(),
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

    // Reclaim GPU-completed retired buffers before checking GC pressure so dead VRAM is freed first.
    const bool near_memory_limit = total_used_memory >= minimum_memory;
    delayed_destruction_ring.Tick(near_memory_limit);

    // If we can obtain the memory info, use it instead of the estimate.
    if (runtime.CanReportMemoryUsage()) {
        total_used_memory = runtime.GetDeviceMemoryUsage();
    }
    if (total_used_memory >= minimum_memory) {
        RunGarbageCollector();
    }
    ++frame_tick;
    RemoveUnusedSparseBuffers();

    for (Async_Buffer& buffer : async_buffers_death_ring) {
        runtime.FreeDeferredStagingBuffer(buffer);
    }
    async_buffers_death_ring.clear();
}

template <class P>
void BufferCache<P>::InvalidateMemory(DAddr device_addr, uint64_t size) {
    DiscardOverwrittenGpuData(device_addr, size);
    memory_tracker.MarkRegionAsCpuModified(device_addr, size);
    MarkBuffersCpuDirty(device_addr, size);
    content_signal.Raise();
}

template <class P>
void BufferCache<P>::WriteMemory(DAddr device_addr, uint64_t size) {
    // Page/block-granularity CPU invalidations do not prove every byte was overwritten.
    coherence_manager.RecordDeviceWrite(device_memory, device_addr, size,
                                        [&] { return runtime.CurrentTick(); },
                                        Coherence::CommandClass::CpuWrite,
                                        Coherence::AccessStage::Host,
                                        Coherence::WriteCertainty::PossiblePartial);
    InvalidateMemory(device_addr, size);
}

template <class P>
void BufferCache<P>::WriteMemoryProvenFull(DAddr device_addr, uint64_t size,
                                           Coherence::CommandClass kind,
                                           Coherence::AccessStage stage) {
    coherence_manager.RecordDeviceWrite(device_memory, device_addr, size,
                                        [&] { return runtime.CurrentTick(); }, kind, stage,
                                        Coherence::WriteCertainty::ProvenFull);
    InvalidateMemory(device_addr, size);
}

template <class P>
void BufferCache<P>::EngineWriteMemory(DAddr device_addr, uint64_t size) {
    coherence_manager.RecordDeviceWrite(device_memory, device_addr, size,
                                        [&] { return runtime.CurrentTick(); },
                                        Coherence::CommandClass::InlineUpload,
                                        Coherence::AccessStage::Transfer,
                                        Coherence::WriteCertainty::ProvenFull,
                                        /*skip_during_mapping_invalidation=*/false);
    ConstBufferWriteMemoryImpl(device_addr, size);
    NoteEngineWrite();
}

template <class P>
void BufferCache<P>::ConstBufferWriteMemoryImpl(DAddr device_addr, uint64_t size) {
    DiscardOverwrittenGpuData(device_addr, size);
    // Guest stores still fault here: untracking would only be undone by the next upload
    memory_tracker.MarkRegionAsCpuModifiedKeepTracking(device_addr, size);
    MarkBuffersCpuDirty(device_addr, size);
    had_const_buffer_write = true;
}

template <class P>
void BufferCache<P>::ConstBufferWriteMemory(DAddr device_addr, uint64_t size) {
    coherence_manager.RecordDeviceWrite(device_memory, device_addr, size,
                                        [&] { return runtime.CurrentTick(); },
                                        Coherence::CommandClass::CpuWrite,
                                        Coherence::AccessStage::Host,
                                        Coherence::WriteCertainty::ProvenFull);
    ConstBufferWriteMemoryImpl(device_addr, size);
}

template <class P>
void BufferCache<P>::DiscardOverwrittenGpuData(DAddr device_addr, uint64_t size) {
    // Query Coherence::Manager directly instead of coarse WordManager::Type::GPU so
    // disjoint byte ranges and already-retired async downloads do not trigger redundant clears.
    const bool has_gpu = HasGpuModifiedRanges() && MayHaveGpuWrites(device_addr, size) &&
                         IsRegionGpuModified(device_addr, size);
    if (CoherenceGranulesActive()) [[unlikely]] {
        (void)coherence_manager.CheckDeviceCpuWrite(
            device_memory, device_addr, size, has_gpu, false,
            coherence_mode == Coherence::ManagerMode::Verify);
    }
    if (has_gpu) {
        ClearDownload(device_addr, size);
        SubtractGpuModifiedRange(device_addr, size);
    } else {
        InvalidateReadbackReferences(device_addr, size);
    }
}

template <class P>
uint64_t BufferCache<P>::WriteMemoryAhead(DAddr device_addr, uint64_t size) {
    const auto holds_gpu_data = [&](DAddr addr, uint64_t length) {
        return memory_tracker.IsRegionGpuModified(addr, length) ||
               AwaitsProtectedDownload(addr, length) ||
               (HasGpuModifiedRanges() && MayHaveGpuWriteHistory(addr, length) &&
                IsRegionGpuModified(addr, length));
    };
    uint64_t clean = size;
    if (holds_gpu_data(device_addr, size)) {
        clean = 0;
        while (clean < size) {
            const uint64_t length = std::min<uint64_t>(Core::DEVICE_PAGESIZE, size - clean);
            if (holds_gpu_data(device_addr + clean, length)) {
                break;
            }
            clean += length;
        }
    }
    if (clean != 0) {
        // Preventive ahead invalidation: no CPU write has occurred on these pages yet.
        InvalidateMemory(device_addr, clean);
    }
    return clean;
}

template <class P>
void BufferCache<P>::CoarseWriteMemory(DAddr device_addr, uint64_t size) {
    // Uploading pages that await a readback would lose the GPU's writes. Those the readback
    // finds unwritten keep the store: upload it after the readback publishes them.
    static const bool temp_no_defer = std::getenv("NXEMU_NO_DEFER_COARSE") != nullptr; // TEMP
    if (!temp_no_defer) {
        coherence_manager.ForEachBufferGpuModifiedInRange(
            device_addr, size, [&](DAddr start, DAddr end) {
                deferred_coarse_writes.Add(start, end - start);
                temp_store_added += end - start; // TEMP
            });
    }
    // The OS keeps watching harvested pages. Keep them tracked across the next upload.
    coherence_manager.ForEachBufferGpuModifiedNotInRange(
        device_addr, size, [&](DAddr start, DAddr end) {
            const uint64_t length = end - start;
            coherence_manager.RecordDeviceWrite(device_memory, start, length,
                                                [&] { return runtime.CurrentTick(); },
                                                Coherence::CommandClass::CpuWrite,
                                                Coherence::AccessStage::Host,
                                                Coherence::WriteCertainty::PossiblePartial);
            ConstBufferWriteMemoryImpl(start, length);
            NoteEngineWrite();
        });
}

template <class P>
void BufferCache<P>::CachedWriteMemory(DAddr device_addr, uint64_t size) {
    const bool is_dirty = IsRegionRegistered(device_addr, size);
    if (!is_dirty) {
        return;
    }
    if (!HasGpuModifiedRanges() || !MayHaveGpuWrites(device_addr, size)) {
        WriteMemory(device_addr, size);
        return;
    }

    tmp_buffer.resize_destructive(size);
    device_memory.ReadBlockUnsafe(device_addr, tmp_buffer.data(), size);

    InlineMemoryImplementation(device_addr, size, tmp_buffer);
}

template <class P>
bool BufferCache<P>::OnCPUWrite(DAddr device_addr, uint64_t size) {
    const bool is_dirty = IsRegionRegistered(device_addr, size);
    if (!is_dirty) {
        return false;
    }
    // A partial CPU write must preserve GPU bytes elsewhere on the same page.
    const bool page_gpu = HasGpuModifiedRanges() && MayHaveGpuWrites(device_addr, size);
    if (CoherenceGranulesActive()) [[unlikely]] {
        (void)coherence_manager.CheckDeviceCpuWrite(
            device_memory, device_addr, size, page_gpu, page_gpu,
            coherence_mode == Coherence::ManagerMode::Verify);
    }
    content_signal.Raise();
    if (page_gpu) {
        return true;
    }
    InvalidateReadbackReferences(device_addr, size);
    memory_tracker.MarkRegionAsCpuModified(device_addr, size);
    MarkBuffersCpuDirty(device_addr, size);
    return false;
}

template <class P>
std::optional<RasterizerDownloadArea> BufferCache<P>::GetFlushArea(DAddr device_addr,
                                                                              uint64_t size) {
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
    area->preemtive = !(HasGpuModifiedRanges() &&
                        MayHaveGpuWrites(device_addr_start_aligned,
                                         device_addr_end_aligned - device_addr_start_aligned));
    memory_tracker.MarkRegionAsPreflushable(device_addr_start_aligned,
                                            device_addr_end_aligned - device_addr_start_aligned);
    return area;
}

template <class P>
void BufferCache<P>::DownloadMemory(DAddr device_addr, uint64_t size) {
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        Coherence::ScopedDependencyCommand cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::CpuReadback,
                       .tick = runtime.CurrentTick(),
                       .mapping_gen = coherence_manager.MappingGeneration(),
                   });
        deps.AddDeviceAccess(device_memory, device_addr, size, Coherence::AccessIntent::Read,
                             Coherence::AccessStage::Host);
    }
    ForEachBufferInRange(device_addr, size, [&](BufferId, Buffer& buffer) {
        DownloadBufferMemory(buffer, device_addr, size);
    });
}

template <class P>
void BufferCache<P>::InvalidateReadbackReferences(DAddr device_addr, uint64_t size) {
    if (!runtime.HasReadbackReferences()) return;
    ForEachBufferInRange(device_addr, size, [&](BufferId, Buffer& buffer) {
        const DAddr begin = std::max(device_addr, buffer.CpuAddr());
        const DAddr end = std::min(device_addr + size, buffer.CpuAddr() + buffer.SizeBytes());
        if (begin < end) runtime.InvalidateReadbackReference(buffer, begin - buffer.CpuAddr(), end - begin);
    });
}

template <class P>
void BufferCache<P>::ClearDownload(DAddr device_addr, uint64_t size) {
    InvalidateReadbackReferences(device_addr, size);
    async_downloads.DeleteAll(device_addr, size);
    for (Common::RangeSet<DAddr>& ranges : pending_download_ranges) {
        ranges.Subtract(device_addr, size);
    }
    coherence_manager.CancelBufferPendingGpuRanges(device_addr, size);
}

template <class P>
bool BufferCache<P>::AcceptsDMACopy(GPUVAddr src_address, GPUVAddr dest_address, uint64_t amount) {
    // This path binds one linear device-memory range on each side. A GPU allocation can
    // span unrelated physical pages, so translating only its first byte is insufficient.
    // Leave these transfers to the page-aware guest-memory path before changing cache state.
    if (amount == 0 || amount > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    const uint64_t src_contiguous = gpu_memory->MaxContinuousRange(src_address, amount);
    const uint64_t dst_contiguous = gpu_memory->MaxContinuousRange(dest_address, amount);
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
    const IR::BufferCopy physical{*cpu_src_address, *cpu_dest_address, static_cast<size_t>(amount)};
    if (physical.Source().Conflicts(physical.Destination())) {
        return false;
    }
    return IsRegionRegistered(*cpu_src_address, amount) ||
           IsRegionRegistered(*cpu_dest_address, amount);
}

template <class P>
bool BufferCache<P>::DMACopy(GPUVAddr src_address, GPUVAddr dest_address, uint64_t amount) {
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
        buffer_a = FindBuffer(*cpu_src_address, static_cast<uint32_t>(amount));
        buffer_b = FindBuffer(*cpu_dest_address, static_cast<uint32_t>(amount));
    } while (channel_state->has_deleted_buffers);
    Buffer& src_buffer = slot_buffers[buffer_a];
    Buffer& dest_buffer = slot_buffers[buffer_b];
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        Coherence::ScopedDependencyCommand cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::BufferCopy,
                       .tick = runtime.CurrentTick(),
                       .mapping_gen = coherence_manager.MappingGeneration(),
                       .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                   });
        deps.AddDeviceAccess(
            device_memory, *cpu_src_address, amount, Coherence::AccessIntent::Read,
            Coherence::AccessStage::Transfer,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Buffer,
                                   .id = src_buffer.ResourceUid(),
                                   .version = src_buffer.WriteVersion(),
                                   .mapping_gen = coherence_manager.MappingGeneration()});
        deps.AddDeviceAccess(
            device_memory, *cpu_dest_address, amount, Coherence::AccessIntent::Write,
            Coherence::AccessStage::Transfer,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Buffer,
                                   .id = dest_buffer.ResourceUid(),
                                   .version = dest_buffer.WriteVersion() + 1,
                                   .mapping_gen = coherence_manager.MappingGeneration()});
    }
    SynchronizeBuffer(src_buffer, *cpu_src_address, static_cast<uint32_t>(amount));
    SynchronizeBuffer(dest_buffer, *cpu_dest_address, static_cast<uint32_t>(amount));
    std::array copies{BufferCopy{
        .src_offset = src_buffer.Offset(*cpu_src_address),
        .dst_offset = dest_buffer.Offset(*cpu_dest_address),
        .size = amount,
    }};

    boost::container::small_vector<std::pair<DAddr, size_t>, 4> tmp_intervals;
    auto mirror = [&](DAddr base_address, DAddr base_address_end) {
        const uint64_t size = base_address_end - base_address;
        const DAddr diff = base_address - *cpu_src_address;
        const DAddr new_base_address = *cpu_dest_address + diff;
        MarkGpuWriteHistory(new_base_address, size);
        tmp_intervals.push_back({new_base_address, size});
        AddUncommittedGpuModifiedRange(new_base_address, size);
        AddUntrackedGpuWrite(new_base_address, size);
    };
    ForEachGpuModifiedInRange(*cpu_src_address, amount, mirror);
    const bool has_new_downloads = !tmp_intervals.empty();
    // This subtraction in this order is important for overlapping copies.
    // Defer clearing the lock-free page bitmap until replacement ranges are installed so
    // concurrent CPU threads never observe a transiently clean page while GPU data moves in.
    if (has_new_downloads) {
        coherence_manager.SubtractBufferGpuModifiedRangeDeferred(*cpu_dest_address, amount);
    } else {
        SubtractGpuModifiedRange(*cpu_dest_address, amount);
    }
    if (CoherenceGranulesActive()) [[unlikely]] {
        coherence_manager.OnDeviceRange(device_memory, Coherence::Manager::RangeEvent::EngineWrite,
                                        *cpu_dest_address, amount);
    }
    for (const std::pair<DAddr, size_t>& pair : tmp_intervals) {
        AddGpuModifiedRange(pair.first, pair.second);
    }
    if (has_new_downloads) {
        coherence_manager.SyncBufferGpuModifiedDevicePages(*cpu_dest_address, amount);
    }
    const BufferCopy& copy = copies[0];
    const IR::BufferAccess read = copy.Source();
    const IR::BufferAccess write = copy.Destination();
    src_buffer.MarkUsage(read.offset, read.size);
    dest_buffer.MarkUsage(write.offset, write.size);
    device_memory.InvalidateNativeReadRegion(*cpu_dest_address, amount);
    runtime.CopyBuffer(dest_buffer, src_buffer, copies, true);
    MarkBufferContentChanged(dest_buffer, *cpu_dest_address, amount);
    // Guest memory is written below without WriteMemory: copies of it made on the CPU are stale
    content_signal.Raise();
    if (has_new_downloads) {
        MarkRegionAsGpuModified(*cpu_dest_address, amount);
    }

    Tegra::Memory::DeviceGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> tmp(device_memory, *cpu_src_address, amount, &tmp_buffer);
    device_memory.PrepareEngineWrite(*cpu_dest_address, amount);
    device_memory.WriteBlockUnsafe(*cpu_dest_address, tmp.data(), amount);
    return true;
}

template <class P>
bool BufferCache<P>::AcceptsDMAClear(GPUVAddr dst_address, uint64_t amount) {
    // The DMA engine counts words. Registration and cache ranges are in bytes.
    if (amount == 0 || amount > std::numeric_limits<uint32_t>::max() / sizeof(uint32_t)) {
        return false;
    }
    const size_t size = amount * sizeof(uint32_t);
    if (gpu_memory->MaxContinuousRange(dst_address, size) != size) {
        return false;
    }
    const std::optional<DAddr> cpu_dst_address = gpu_memory->GpuToCpuAddress(dst_address);
    return cpu_dst_address && IsRegionRegistered(*cpu_dst_address, size);
}

template <class P>
bool BufferCache<P>::DMAClear(GPUVAddr dst_address, uint64_t amount, uint32_t value) {
    if (!AcceptsDMAClear(dst_address, amount)) {
        return false;
    }
    const std::optional<DAddr> cpu_dst_address = gpu_memory->GpuToCpuAddress(dst_address);
    const size_t size = amount * sizeof(uint32_t);
    if (CoherenceGranulesActive()) [[unlikely]] {
        coherence_manager.OnDeviceRange(device_memory, Coherence::Manager::RangeEvent::EngineWrite,
                                        *cpu_dst_address, size);
    }
    ClearDownload(*cpu_dst_address, size);
    SubtractGpuModifiedRange(*cpu_dst_address, size);

    const BufferId buffer = FindBuffer(*cpu_dst_address, static_cast<uint32_t>(size));
    Buffer& dest_buffer = slot_buffers[buffer];
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        Coherence::ScopedDependencyCommand cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::BufferClear,
                       .tick = runtime.CurrentTick(),
                       .mapping_gen = coherence_manager.MappingGeneration(),
                       .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                   });
        deps.AddDeviceAccess(
            device_memory, *cpu_dst_address, size, Coherence::AccessIntent::Write,
            Coherence::AccessStage::Transfer,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Buffer,
                                   .id = dest_buffer.ResourceUid(),
                                   .version = dest_buffer.WriteVersion() + 1,
                                   .mapping_gen = coherence_manager.MappingGeneration()});
    }
    const uint32_t offset = dest_buffer.Offset(*cpu_dst_address);
    device_memory.InvalidateNativeReadRegion(*cpu_dst_address, size);
    runtime.ClearBuffer(dest_buffer, offset, size, value);
    MarkBufferContentChanged(dest_buffer, *cpu_dst_address, size);
    content_signal.Raise();
    dest_buffer.MarkUsage(offset, size);
    return true;
}

template <class P>
bool BufferCache<P>::CanObtainContinuousBuffer(GPUVAddr gpu_addr, uint32_t size,
                                               uint32_t required_alignment) const {
    if (size == 0) {
        return false;
    }
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!device_addr || gpu_memory->MaxContinuousRange(gpu_addr, size) < size) {
        return false;
    }
    // Buffers start on a caching page, so a power-of-two alignment up to that page holds in the
    // buffer exactly when it holds in device memory. Other alignments depend on the buffer
    // ObtainBuffer picks: the caller checks the offset it returns.
    if (required_alignment > 1 && std::has_single_bit(required_alignment) &&
        required_alignment <= CACHING_PAGESIZE) {
        return (*device_addr % required_alignment) == 0;
    }
    return true;
}

template <class P>
std::pair<typename P::Buffer*, uint32_t> BufferCache<P>::ObtainBuffer(GPUVAddr gpu_addr, uint32_t size,
                                                                 ObtainBufferSynchronize sync_info,
                                                                 ObtainBufferOperation post_op) {
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!device_addr) {
        return {&slot_buffers[NULL_BUFFER_ID], 0};
    }
    return ObtainCPUBuffer(*device_addr, size, sync_info, post_op);
}

template <class P>
std::pair<typename P::Buffer*, uint32_t> BufferCache<P>::ObtainCPUBuffer(
    DAddr device_addr, uint32_t size, ObtainBufferSynchronize sync_info, ObtainBufferOperation post_op) {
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
        MarkWrittenBuffer(buffer_id, device_addr, size, false, 1);
        break;
    case ObtainBufferOperation::DiscardWrite: {
        NotifyDiscardedGpuWrite(device_addr, size);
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
void BufferCache<P>::BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr,
                                               uint32_t size) {
    Binding& binding = channel_state->uniform_buffers[stage][index];
    // Mappings only change under the GPU execution lock: same generation, same translation
    BufferCacheChannelInfo::UniformSource& source =
        channel_state->uniform_sources[stage][index];
    const uint64_t mapping_generation = gpu_memory->MappingGeneration();
    const uint64_t binding_value = binding_signal.Value();
    if (source.binding_signal != binding_value) {
        binding.buffer_id = BufferId{};
        // No rebind was signaled: the owning draw would keep the cleared slot
        graphics_state_owner = nullptr;
    } else if (source.address == gpu_addr &&
               source.mapping_generation == mapping_generation && binding.size == size) {
        // A clamped or disabled binding never matches the requested size: it is rebuilt
        return;
    }
    source = {.address = gpu_addr,
              .mapping_generation = mapping_generation,
              .binding_signal = binding_value};
    // Games often bind 64 KiB at the end of a smaller allocation. Past the mapped range the
    // device addresses belong to nothing, and uploading them read unmapped memory.
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddressClamped(gpu_addr, size);
    if (!device_addr || size == 0) {
        binding = NULL_BINDING;
        return;
    }
    if (binding.device_addr == *device_addr && binding.size == size) {
        return;
    }
    binding = Binding{.device_addr = *device_addr, .size = size};
}

template <class P>
void BufferCache<P>::DisableGraphicsUniformBuffer(size_t stage, uint32_t index) {
    channel_state->uniform_buffers[stage][index] = NULL_BINDING;
}

template <class P>
bool BufferCache<P>::PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                                     UniformPrefetch& prefetch) {
    if constexpr (!UniformPrefetchable<Runtime>) {
        return false;
    } else {
        if (stage >= NUM_STAGES || index >= NUM_GRAPHICS_UNIFORM_BUFFERS) {
            return false;
        }
        const uint32_t size = std::min(prefetch_sizes[stage][index].load(std::memory_order_relaxed),
                                  max_size);
        const bool read_in_place = guest_ram_imported && size > DEFAULT_SKIP_CACHE_SIZE &&
                                   !device_memory.IsExcludedFromInPlace(device_addr, size);
        if (size == 0 || read_in_place || device_memory.IsEngineWritten(device_addr, size)) {
            return false;
        }
        uint8_t* copy{};
        uint32_t offset{};
        if (!runtime.AllocatePrefetch(size, offset, copy)) {
            return false;
        }
        if (const uint8_t* const guest = device_memory.GetSpan(device_addr, size)) {
            std::memcpy(copy, guest, size);
        } else {
            device_memory.ReadBlockUnsafe(device_addr, copy, size);
        }
        prefetch = {device_addr, size, offset};
        return true;
    }
}

template <class P>
uint64_t BufferCache<P>::UniformPrefetchPosition() {
    if constexpr (!UniformPrefetchable<Runtime>) {
        return 0;
    } else {
        return runtime.PrefetchPosition();
    }
}

template <class P>
void BufferCache<P>::ApplyUniformPrefetch(size_t stage, uint32_t index,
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
void BufferCache<P>::ResetUniformPrefetch(uint64_t position) {
    if (prefetch_slots_used) {
        prefetch_slots = {};
        prefetch_slots_used = false;
    }
    if constexpr (UniformPrefetchable<Runtime>) {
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
void BufferCache<P>::UpdateGeometryBuffers(bool is_indexed, bool is_indirect,
                                           bool captures_outputs) {
    // The draws taking this path bind no sparse buffer: the last draw's must not alias theirs
    ++sparse_bind_tick;
    has_bound_sparse = false;
    has_written_sparse = false;
    BufferOperations([&] {
        if (is_indexed) {
            UpdateIndexBuffer();
        }
        UpdateVertexBuffers();
        if (captures_outputs) {
            UpdateTransformFeedbackBuffers();
        }
        if (is_indirect && current_draw_indirect) {
            UpdateDrawIndirect();
        }
    });
}

template <class P>
void BufferCache<P>::UpdateUniformBuffersMask(size_t stage, uint32_t mask) {
    if (mask == 0) {
        return;
    }
    BufferOperations([&] {
        ForEachEnabledBit(mask, [&](uint32_t index) {
            Binding& binding = channel_state->uniform_buffers[stage][index];
            if (!binding.buffer_id) {
                binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
            }
        });
    });
}

template <class P>
void BufferCache<P>::UpdateDrawBuffers(bool is_indexed, bool is_indirect) {
    BufferOperations([&] {
        if (is_indexed) {
            UpdateIndexBuffer();
        }
        UpdateVertexBuffers();
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            UpdateUniformBuffers(stage);
        }
        if (is_indirect && current_draw_indirect) {
            UpdateDrawIndirect();
        }
    });
}

template <class P>
void BufferCache<P>::UpdateComputeBuffers(const VideoCommon::IR::ComputeCommand& command) {
    do {
        channel_state->has_deleted_buffers = false;
        DoUpdateComputeBuffers(command);
    } while (channel_state->has_deleted_buffers);
}

template <class P>
void BufferCache<P>::BindHostGeometryBuffers(bool is_indexed) {
    // Taken before synchronizing: a write meanwhile is seen next draw
    geometry_stamp = CurrentGeometryStamp();
    if (is_indexed) {
        BindHostIndexBuffer();
    } else if (current_draw_indirect == nullptr) {
        const VertexRange vertices = CurrentVertexRange();
        if (vertices.topology == Maxwell::PrimitiveTopology::Quads ||
            vertices.topology == Maxwell::PrimitiveTopology::QuadStrip) {
            runtime.BindQuadIndexBuffer(vertices.topology, vertices.first, vertices.count);
        }
    }
    BindHostVertexBuffers();
    BindHostTransformFeedbackBuffers();
    if (current_draw_indirect) {
        BindHostDrawIndirectBuffers();
    }
}

template <class P>
bool BufferCache<P>::BindHostUniformBuffer(size_t stage, uint32_t index) {
    return BindHostGraphicsUniformBuffer(stage, index);
}

template <class P>
void BufferCache<P>::BindHostStageStorageAndTextureBuffers(size_t stage) {
    BindHostGraphicsStorageBuffers(stage);
    BindHostGraphicsTextureBuffers(stage);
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
std::tuple<typename P::Buffer*, uint32_t, uint32_t> BufferCache<P>::VertexBufferBinding(uint32_t index) {
    const Binding& binding = channel_state->vertex_buffers[index];
    if (binding.buffer_id == NULL_BUFFER_ID || binding.size == 0) {
        return {nullptr, 0, 0};
    }
    Buffer& buffer = slot_buffers[binding.buffer_id];
    TouchBuffer(buffer, binding.buffer_id);
    SynchronizeBuffer(buffer, binding.device_addr, binding.size);
    const uint32_t offset = buffer.Offset(binding.device_addr);
    buffer.MarkUsage(offset, binding.size);
    return {&buffer, offset, binding.size};
}

template <class P>
std::tuple<typename P::Buffer*, uint32_t, uint32_t> BufferCache<P>::IndexBufferBinding() {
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
    const uint32_t offset = buffer.Offset(binding.device_addr);
    buffer.MarkUsage(offset, binding.size);
    return {&buffer, offset, binding.size};
}

template <class P>
void BufferCache<P>::RecordGraphicsBufferAccesses(bool is_indexed, bool is_indirect,
                                                  bool captures_outputs) {
    if (!coherence_manager.DependenciesEnabled()) [[likely]] {
        return;
    }
    Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
    const uint64_t map_gen = coherence_manager.MappingGeneration();
    const auto record_binding = [&](const Binding& binding, uint32_t size,
                                    Coherence::AccessIntent intent, Coherence::AccessStage stage,
                                    bool untracked = false,
                                    Coherence::WriteCertainty certainty =
                                        Coherence::WriteCertainty::PossiblePartial) {
        if (untracked) {
            deps.AddUnknownAccess(Coherence::AccessIntent::Write, stage);
        }
        if (size == 0) {
            return;
        }
        // An invalidated binding keeps its range until rebinding. BufferId{}
        // is the invalid slot sentinel, distinct from the explicit null buffer.
        if (binding.is_sparse || !slot_buffers.contains(binding.buffer_id)) {
            deps.AddUnknownAccess(intent, stage);
            return;
        }
        if (binding.buffer_id == NULL_BUFFER_ID) {
            return;
        }
        if (binding.buffer_id == inline_buffer_id) {
            return;
        }
        const Buffer& buffer = slot_buffers[binding.buffer_id];
        deps.AddDeviceAccess(
            device_memory, binding.device_addr, size, intent, stage,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Buffer,
                                   .id = buffer.ResourceUid(),
                                   .version = buffer.WriteVersion(),
                                   .mapping_gen = map_gen},
            Coherence::ImageSubresource{}, certainty);
    };

    if (is_indexed) {
        const Binding& index = channel_state->index_buffer;
        if (channel_state->is_index_buffer_sparse) {
            // Indirect draws can address the entire sparse index range. Its
            // assembled host buffer has no single guest backing slot. Retain
            // all potential producers without walking every unmapped page.
            deps.AddUnknownAccess(Coherence::AccessIntent::Read,
                                  Coherence::AccessStage::VertexInput);
        } else {
            Binding used = index;
            if (!is_indirect && ir_draw && ir_draw->command.args.indexed) {
                const IndexRange range = CurrentIndexRange();
                const uint64_t offset = static_cast<uint64_t>(range.first) * range.index_bytes;
                const uint64_t bytes = static_cast<uint64_t>(range.count) * range.index_bytes;
                if (range.inline_indices.empty() && bytes != 0 && offset + bytes <= index.size &&
                    !index.is_sparse && used.device_addr <= std::numeric_limits<DAddr>::max() - offset) {
                    used.device_addr += offset;
                    used.size = static_cast<uint32_t>(bytes);
                }
            }
            record_binding(used, used.size, Coherence::AccessIntent::Read,
                           Coherence::AccessStage::VertexInput);
        }
    }
    ForEachEnabledBit(channel_state->active_vertex_buffers_mask, [&](uint32_t i) {
        const Binding& vb = channel_state->vertex_buffers[i];
        Binding used = vb;
        if (!is_indirect && !is_indexed && !vb.is_sparse && ir_draw &&
            ir_draw->vertex_input && ir_draw->vertex_buffers &&
            (ir_draw->vertex_input->instanced_mask & (1u << i)) == 0) {
            const IR::DrawArgs& args = ir_draw->command.args;
            const uint32_t stride = ir_draw->vertex_buffers->buffers[i].stride;
            uint32_t min_offset = std::numeric_limits<uint32_t>::max();
            uint32_t max_extent = 0;
            for (const IR::VertexInputBlock::Attribute& attr : ir_draw->vertex_input->attributes) {
                if (attr.enable && attr.buffer == i) {
                    const uint32_t off = static_cast<uint32_t>(attr.offset);
                    min_offset = std::min(min_offset, off);
                    // Include native format widening and alignment reads.
                    max_extent = std::max(max_extent, off + 16u);
                }
            }
            const uint64_t end = static_cast<uint64_t>(args.first) + args.count;
            if (!args.indexed && args.count && min_offset < max_extent &&
                end <= std::numeric_limits<uint32_t>::max()) {
                const Coherence::ByteRange narrowed = Coherence::NarrowVertexBufferRange(
                    vb.size, stride, args.first, args.count, min_offset, max_extent);
                if (narrowed.size != 0 &&
                    used.device_addr <= std::numeric_limits<DAddr>::max() - narrowed.offset) {
                    used.device_addr += narrowed.offset;
                    used.size = static_cast<uint32_t>(narrowed.size);
                }
            }
        }
        record_binding(used, used.size, Coherence::AccessIntent::Read,
                       Coherence::AccessStage::VertexInput);
    });
    if (is_indirect && current_draw_indirect != nullptr) {
        const Binding& indirect = channel_state->indirect_buffer_binding;
        record_binding(indirect, indirect.size, Coherence::AccessIntent::Read,
                       Coherence::AccessStage::Indirect);
        if (current_draw_indirect->include_count) {
            const Binding& count = channel_state->count_buffer_binding;
            record_binding(count, count.size, Coherence::AccessIntent::Read,
                           Coherence::AccessStage::Indirect);
        }
    }
    if (captures_outputs) {
        for (const Binding& xfb : channel_state->transform_feedback_buffers) {
            if (xfb.size != 0 && xfb.buffer_id != NULL_BUFFER_ID) {
                record_binding(xfb, xfb.size, Coherence::AccessIntent::Write,
                               Coherence::AccessStage::TransformFeedback);
            }
        }
    }
    for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
        ForEachEnabledBit(channel_state->enabled_uniform_buffer_masks[stage], [&](uint32_t i) {
            const Binding& ubo = channel_state->uniform_buffers[stage][i];
            const uint32_t used = channel_state->uniform_buffer_sizes
                                 ? std::min(ubo.size, (*channel_state->uniform_buffer_sizes)[stage][i])
                                 : ubo.size;
            record_binding(ubo, used, Coherence::AccessIntent::Read,
                           Coherence::AccessStage::Uniform);
        });
        ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](uint32_t i) {
            const Binding& ssbo = channel_state->storage_buffers[stage][i];
            const bool written = ((channel_state->written_storage_buffers[stage] >> i) & 1U) != 0;
            const bool untracked =
                ((channel_state->untracked_storage_buffers[stage] >> i) & 1U) != 0;
            record_binding(ssbo, ssbo.size,
                           written ? Coherence::AccessIntent::ReadWrite
                                   : Coherence::AccessIntent::Read,
                           Coherence::AccessStage::Storage, untracked);
        });
        ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](uint32_t i) {
            const Binding& tbo = channel_state->texture_buffers[stage][i];
            const bool written = ((channel_state->written_texture_buffers[stage] >> i) & 1U) != 0;
            record_binding(tbo, tbo.size,
                           written ? Coherence::AccessIntent::ReadWrite
                                   : Coherence::AccessIntent::Read,
                           Coherence::AccessStage::Texture);
        });
    }
}

template <class P>
void BufferCache<P>::BindHostComputeBuffers(const VideoCommon::IR::ComputeCommand& launch) {
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        const uint64_t map_gen = coherence_manager.MappingGeneration();
        Coherence::ScopedDependencyCommand cmd;
        if (!deps.HasActiveCommand()) {
            cmd.Begin(&deps, Coherence::CommandDescriptor{
                                 .kind = launch.indirect_address
                                             ? Coherence::CommandClass::ComputeIndirect
                                             : Coherence::CommandClass::Compute,
                                 .tick = runtime.CurrentTick(),
                                 .mapping_gen = map_gen,
                                 .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                             });
        }
        if (launch.indirect_address) {
            deps.AddGuestAccess(*gpu_memory, device_memory, *launch.indirect_address,
                                IR::ComputeCommand::ArgumentBytes, Coherence::AccessIntent::Read,
                                Coherence::AccessStage::Indirect);
        }
        const auto record = [&](const Binding& binding, uint32_t size, bool written, bool untracked,
                                Coherence::AccessStage stage) {
            if (untracked) {
                deps.AddUnknownAccess(Coherence::AccessIntent::Write, stage);
            }
            if (size == 0) {
                return;
            }
            if (binding.is_sparse || binding.buffer_id == NULL_BUFFER_ID ||
                !slot_buffers.contains(binding.buffer_id)) {
                deps.AddUnknownAccess(
                    written ? Coherence::AccessIntent::ReadWrite : Coherence::AccessIntent::Read,
                    stage);
                return;
            }
            const Buffer& buffer = slot_buffers[binding.buffer_id];
            deps.AddDeviceAccess(
                device_memory, binding.device_addr, size,
                written ? Coherence::AccessIntent::ReadWrite : Coherence::AccessIntent::Read, stage,
                Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Buffer,
                                       .id = buffer.ResourceUid(),
                                       .version = buffer.WriteVersion(),
                                       .mapping_gen = map_gen},
                Coherence::ImageSubresource{}, Coherence::WriteCertainty::PossiblePartial);
        };
        ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](uint32_t i) {
            const Binding& binding = channel_state->compute_uniform_buffers[i];
            record(binding,
                   std::min(binding.size, (*channel_state->compute_uniform_buffer_sizes)[i]), false,
                   false, Coherence::AccessStage::Uniform);
        });
        ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](uint32_t i) {
            const Binding& binding = channel_state->compute_storage_buffers[i];
            record(binding, binding.size,
                   ((channel_state->written_compute_storage_buffers >> i) & 1U) != 0,
                   ((channel_state->untracked_compute_storage_buffers >> i) & 1U) != 0,
                   Coherence::AccessStage::Compute);
        });
        ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](uint32_t i) {
            const Binding& binding = channel_state->compute_texture_buffers[i];
            record(binding, binding.size,
                   ((channel_state->written_compute_texture_buffers >> i) & 1U) != 0, false,
                   Coherence::AccessStage::Texture);
        });
    }
    BindHostComputeUniformBuffers();
    binding_compute = true;
    BindHostComputeStorageBuffers();
    BindHostComputeTextureBuffers();
    binding_compute = false;
}

template <class P>
void BufferCache<P>::SetUniformBuffersState(const std::array<uint32_t, NUM_STAGES>& mask,
                                            const UniformBufferSizes* sizes) {
    channel_state->enabled_uniform_buffer_masks = mask;
    channel_state->uniform_buffer_sizes = sizes;
    graphics_state_owner = nullptr;
}

template <class P>
void BufferCache<P>::SetComputeUniformBufferState(uint32_t mask,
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
void BufferCache<P>::BindGraphicsStorageBuffer(size_t stage, size_t ssbo_index, uint32_t cbuf_index,
                                               uint32_t cbuf_offset, bool is_written,
                                               bool untracked_writes_only, uint32_t indirect_offset) {
    channel_state->enabled_storage_buffers[stage] |= uint64_t{1} << ssbo_index;
    channel_state->written_storage_buffers[stage] |= uint64_t{is_written} << ssbo_index;
    channel_state->untracked_storage_buffers[stage] |=
        uint64_t{SkipsWriteTracking(untracked_writes_only)} << ssbo_index;

    const Tegra::Engines::Maxwell3D::State::ShaderStageInfo& cbufs = maxwell3d->state.shader_stages[stage];
    const GPUVAddr ssbo_addr = cbufs.const_buffers[cbuf_index].address + cbuf_offset;
    // NVN keeps the address and size of each stage's storage buffers here. Other pointers are bare.
    const uint32_t nvn_slots = 0x110 + static_cast<uint32_t>(stage) * 0x100;
    const bool has_size = !is_written && cbuf_index == 0 && cbuf_offset >= nvn_slots &&
                          cbuf_offset < nvn_slots + 0x100 && (cbuf_offset - nvn_slots) % 0x10 == 0;
    channel_state->storage_buffers[stage][ssbo_index] =
        Tegra::IsSwitch2Gpu()
            ? NativeStorageBufferBinding(ssbo_addr, indirect_offset, is_written, has_size)
            : StorageBufferBinding(ssbo_addr, cbuf_index, cbuf_offset, is_written);
}

template <class P>
std::pair<GPUVAddr, uint32_t> BufferCache<P>::BindGraphicsStorageBufferRange(size_t stage,
                                                                        size_t ssbo_index,
                                                                        GPUVAddr gpu_addr,
                                                                        uint32_t size,
                                                                        bool is_written) {
    channel_state->enabled_storage_buffers[stage] |= uint64_t{1} << ssbo_index;
    const uint32_t alignment = runtime.GetStorageBufferAlignment();
    const GPUVAddr aligned_gpu_addr = Common::AlignDown(gpu_addr, alignment);
    const uint32_t aligned_size = static_cast<uint32_t>(gpu_addr - aligned_gpu_addr) + size;
    const std::optional<DAddr> device_addr =
        size != 0 ? gpu_memory->GpuToCpuAddress(aligned_gpu_addr) : std::nullopt;
    if (!device_addr ||
        gpu_memory->MaxContinuousRange(aligned_gpu_addr, aligned_size) != aligned_size) {
        channel_state->storage_buffers[stage][ssbo_index] = NULL_BINDING;
        return {0, 0};
    }
    channel_state->written_storage_buffers[stage] |= uint64_t{is_written} << ssbo_index;
    channel_state->storage_buffers[stage][ssbo_index] = Binding{
        .device_addr = *device_addr,
        .size = aligned_size,
        .buffer_id = BufferId{},
    };
    return {aligned_gpu_addr, aligned_size};
}

template <class P>
bool BufferCache<P>::RecordReadOnlyGraphicsBuffers(uint32_t stage_mask,
                                                   ReadOnlyBufferUses& uses) const {
    uses.clear();
    if (has_bound_sparse) {
        return false;
    }
    for (uint32_t mask = stage_mask; mask != 0; mask &= mask - 1) {
        const size_t stage = static_cast<size_t>(std::countr_zero(mask));
        if (channel_state->written_storage_buffers[stage] != 0 ||
            channel_state->written_texture_buffers[stage] != 0) {
            return false;
        }
        const auto record = [&](const Binding& binding, uint32_t index, bool is_texture) {
            uses.push_back(ReadOnlyBufferUse{
                .device_addr = binding.device_addr,
                .size = binding.size,
                .write_version = slot_buffers[binding.buffer_id].WriteVersion(),
                .buffer_id = binding.buffer_id,
                .stage = static_cast<uint8_t>(stage),
                .index = static_cast<uint8_t>(index),
                .is_texture = is_texture,
            });
        };
        bool sparse = false;
        ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](uint32_t index) {
            const Binding& binding = channel_state->storage_buffers[stage][index];
            sparse |= binding.is_sparse;
            record(binding, index, false);
        });
        ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](uint32_t index) {
            const TextureBufferBinding& binding = channel_state->texture_buffers[stage][index];
            sparse |= binding.is_sparse;
            record(binding, index, true);
        });
        if (sparse) {
            uses.clear();
            return false;
        }
    }
    return true;
}

template <class P>
bool BufferCache<P>::ReuseReadOnlyGraphicsBuffers(uint32_t stage_mask, const ReadOnlyBufferUses& uses,
                                                  uint64_t recorded_binding_signal) {
    // A deleted or joined buffer raises the binding signal. Without it, a range that resolves to
    // the same addresses is still held by the recorded buffer.
    if (has_bound_sparse || binding_signal.Value() != recorded_binding_signal) {
        return false;
    }
    uint32_t storage_count = 0;
    for (uint32_t mask = stage_mask; mask != 0; mask &= mask - 1) {
        const size_t stage = static_cast<size_t>(std::countr_zero(mask));
        if (channel_state->written_storage_buffers[stage] != 0) {
            return false;
        }
        storage_count += static_cast<uint32_t>(std::popcount(channel_state->enabled_storage_buffers[stage]));
    }
    uint32_t recorded_storage = 0;
    for (const ReadOnlyBufferUse& use : uses) {
        const Binding& binding =
            use.is_texture ? static_cast<const Binding&>(channel_state->texture_buffers[use.stage][use.index])
                           : channel_state->storage_buffers[use.stage][use.index];
        if (!use.is_texture) {
            ++recorded_storage;
            if (((channel_state->enabled_storage_buffers[use.stage] >> use.index) & 1) == 0) {
                return false;
            }
        } else if (binding.buffer_id != use.buffer_id) {
            return false;
        }
        // Written pages are uploaded before the draw that reads them: the version only stays
        // the same while the bound range is clean
        if (binding.is_sparse || binding.device_addr != use.device_addr ||
            binding.size != use.size ||
            slot_buffers[use.buffer_id].WriteVersion() != use.write_version) {
            return false;
        }
    }
    if (recorded_storage != storage_count) {
        return false;
    }
    for (const ReadOnlyBufferUse& use : uses) {
        Buffer& buffer = slot_buffers[use.buffer_id];
        if (!use.is_texture) {
            channel_state->storage_buffers[use.stage][use.index].buffer_id = use.buffer_id;
        }
        buffer.MarkUsage(buffer.Offset(use.device_addr), use.size);
    }
    return true;
}

template <class P>
void BufferCache<P>::UnbindGraphicsTextureBuffers(size_t stage) {
    channel_state->enabled_texture_buffers[stage] = 0;
    channel_state->written_texture_buffers[stage] = 0;
}

template <class P>
void BufferCache<P>::BindGraphicsTextureBuffer(size_t stage, size_t tbo_index, GPUVAddr gpu_addr,
                                               uint32_t size, PixelFormat format, bool is_written) {
    channel_state->enabled_texture_buffers[stage] |= 1U << tbo_index;
    channel_state->written_texture_buffers[stage] |= (is_written ? 1U : 0U) << tbo_index;
    channel_state->texture_buffers[stage][tbo_index] =
        GetTextureBufferBinding(gpu_addr, size, format);
}

template <class P>
void BufferCache<P>::UnbindComputeStorageBuffers() {
    channel_state->enabled_compute_storage_buffers = 0;
    channel_state->written_compute_storage_buffers = 0;
    channel_state->untracked_compute_storage_buffers = 0;
}

template <class P>
void BufferCache<P>::BindComputeStorageBuffer(const VideoCommon::IR::ComputeCommand& launch_desc,
                                              size_t ssbo_index, uint32_t cbuf_index, uint32_t cbuf_offset,
                                              bool is_written, bool untracked_writes_only,
                                              uint32_t indirect_offset) {
    if (ssbo_index >= channel_state->compute_storage_buffers.size()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Storage buffer index {} exceeds maximum storage buffer count",
                  ssbo_index);
        return;
    }
    channel_state->enabled_compute_storage_buffers |= uint64_t{1} << ssbo_index;
    channel_state->written_compute_storage_buffers |= uint64_t{is_written} << ssbo_index;
    channel_state->untracked_compute_storage_buffers |=
        uint64_t{SkipsWriteTracking(untracked_writes_only)} << ssbo_index;

    ASSERT(launch_desc.Enabled(cbuf_index));
    if (!launch_desc.Enabled(cbuf_index)) [[unlikely]] {
        channel_state->compute_storage_buffers[ssbo_index] = NULL_BINDING;
        return;
    }

    const GPUVAddr ssbo_addr = launch_desc.constant_buffer_addresses[cbuf_index] + cbuf_offset;
    channel_state->compute_storage_buffers[ssbo_index] =
        Tegra::IsSwitch2Gpu()
            ? NativeStorageBufferBinding(ssbo_addr, indirect_offset, is_written, true)
            : StorageBufferBinding(ssbo_addr, cbuf_index, cbuf_offset, is_written);
}

template <class P>
void BufferCache<P>::UnbindComputeTextureBuffers() {
    channel_state->enabled_compute_texture_buffers = 0;
    channel_state->written_compute_texture_buffers = 0;
}

template <class P>
void BufferCache<P>::BindComputeTextureBuffer(size_t tbo_index, GPUVAddr gpu_addr, uint32_t size,
                                              PixelFormat format, bool is_written) {
    if (tbo_index >= channel_state->compute_texture_buffers.size()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Texture buffer index {} exceeds maximum texture buffer count",
                  tbo_index);
        return;
    }
    channel_state->enabled_compute_texture_buffers |= 1U << tbo_index;
    channel_state->written_compute_texture_buffers |= (is_written ? 1U : 0U) << tbo_index;
    channel_state->compute_texture_buffers[tbo_index] =
        GetTextureBufferBinding(gpu_addr, size, format);
}

template <class P>
void BufferCache<P>::FlushCachedWrites() {
    memory_tracker.FlushCachedWrites();
}

template <class P>
bool BufferCache<P>::HasUncommittedFlushes() const noexcept {
    return coherence_manager.HasUncommittedBufferFlushes();
}

template <class P>
void BufferCache<P>::AccumulateFlushes() {
    coherence_manager.AccumulateBufferFlushes();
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

    if (!coherence_manager.HasCommittedBufferFlushes()) {
        async_buffers.emplace_back(std::optional<Async_Buffer>{});
        return;
    }

    coherence_manager.CoalesceCommittedBufferFlushes();

    // The bool tells that the bitmap of written pages records every GPU write of the copy
    boost::container::small_vector<std::tuple<BufferCopy, BufferId, bool>, 16> downloads;
    uint64_t total_size_bytes = 0;
    coherence_manager.ForEachCommittedBufferFlush([&](DAddr interval_lower, DAddr interval_upper) {
        const std::size_t size = interval_upper - interval_lower;
        const DAddr device_addr = interval_lower;
        ForEachBufferInRange(device_addr, size, [&](BufferId buffer_id, Buffer& buffer) {
            const DAddr buffer_start = buffer.CpuAddr();
            const DAddr buffer_end = buffer_start + buffer.SizeBytes();
            const DAddr new_start = std::max(buffer_start, device_addr);
            const DAddr new_end = std::min(buffer_end, device_addr + size);
            memory_tracker.ForEachDownloadRange(
                new_start, new_end - new_start, false,
                [&](uint64_t device_addr_out, uint64_t range_size) {
                    const DAddr buffer_addr = buffer.CpuAddr();
                    const auto add_copy = [&](DAddr start, DAddr end, bool tracked) {
                        const uint64_t new_offset = start - buffer_addr;
                        const uint64_t new_size = end - start;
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
                        constexpr uint64_t align = 64ULL;
                        constexpr uint64_t mask = ~(align - 1ULL);
                        total_size_bytes += (new_size + align - 1) & mask;
                    };
                    // Ranges with untracked writes are downloaded whole, the others only
                    // where compute shaders marked their pages
                    const auto add_download = [&](DAddr start, DAddr end) {
                        DAddr tracked_start = start;
                        coherence_manager.ForEachBufferUntrackedGpuWriteInRange(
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
                        coherence_manager.ForEachBufferGpuModifiedInRange(
                            download_start, download_end - download_start, add_download);
                    }
                });
        });
    });
    coherence_manager.ClearCommittedBufferFlushes();
    { // TEMP download stats
        static uint64_t commits, bytes, untracked, copies; static auto last = std::chrono::steady_clock::now();
        ++commits; bytes += total_size_bytes; copies += downloads.size();
        for (const auto& d : downloads) if (!std::get<2>(d)) untracked += std::get<0>(d).size;
        if (std::chrono::steady_clock::now() - last > std::chrono::seconds(3)) {
            LOG_INFO(HW_GPU, "TEMP buffer downloads 3 s: {} commits {} copies {} KiB ({} KiB untracked) deferred stores: uploaded pages {} on marked pages {} under whole readbacks {} B added {} KiB pending {} KiB", commits, copies, bytes >> 10, untracked >> 10, temp_store_up, temp_store_marked, temp_store_whole, temp_store_added >> 10, [&] { uint64_t n = 0; deferred_coarse_writes.ForEach([&](DAddr a, DAddr b) { n += b - a; }); return n >> 10; }()); temp_store_added = 0; temp_store_up = temp_store_marked = temp_store_whole = 0;
            commits = bytes = untracked = copies = 0; last = std::chrono::steady_clock::now();
        }
    }
    if (downloads.empty()) {
        async_buffers.emplace_back(std::optional<Async_Buffer>{});
        return;
    }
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
    for (Async_Buffer& buffer : async_buffers_death_ring) {
        runtime.FreeDeferredStagingBuffer(buffer);
    }
    async_buffers_death_ring.clear();
    incomplete_downloads.emplace_back(runtime.CurrentTick(), total_size_bytes);
    incomplete_download_bytes += total_size_bytes;
    Async_Buffer download_staging = runtime.DownloadStagingBuffer(total_size_bytes, true);
    std::optional<Async_Buffer> flag_staging;
    uint64_t flag_bytes = 0;
    for (auto& [copy, id, tracked] : downloads) {
        const DAddr device_addr = slot_buffers[id].CpuAddr() + copy.src_offset;
        tracked = tracked && runtime.CanTrackedReadback(copy, device_addr);
        if (tracked) {
            flag_bytes += TrackedPages(device_addr, copy.size) * sizeof(uint32_t);
        } else if (runtime.CanDifferentialReadback(slot_buffers[id], copy)) {
            flag_bytes += Common::DivCeil(copy.size, 65536ULL) * sizeof(uint32_t);
        }
    }
    if (flag_bytes) flag_staging = runtime.DownloadStagingBuffer(flag_bytes, true);
    std::vector<uint64_t> flag_offsets;
    std::vector<uint64_t> tracked_flag_offsets;
    tracked_flag_offsets.reserve(downloads.size());
    std::vector<Common::ReadbackCpuCopy> cpu_copies;
    if (flag_staging) flag_offsets.reserve(downloads.size());
    if (flag_staging) cpu_copies.reserve(downloads.size());
    uint64_t next_flag_offset = 0;
    boost::container::small_vector<BufferCopy, 4> normalized_copies;
    Common::RangeSet<DAddr> download_ranges;
    runtime.PreCopyBarrier();
    const bool any_tracked = std::ranges::any_of(
        downloads, [](const std::tuple<BufferCopy, BufferId, bool>& d) { return std::get<2>(d); });
    if (any_tracked) runtime.PreTrackedReadbackBarrier();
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
        if (tracked) {
            runtime.TrackedReadback(buffer, download_staging, *flag_staging, copy,
                                    next_flag_offset, orig_device_addr);
            if (TempTrackVerify()) { // TEMP: the whole range too, to find missed pages
                runtime.CopyBuffer(download_staging.buffer, buffer, copies, false);
            }
        } else if (flag_staging) {
            differential = runtime.DifferentialReadback(buffer, download_staging,
                                                      *flag_staging, copy, next_flag_offset);
        }
        if (!differential) runtime.InvalidateReadbackReference(buffer, copy.src_offset, copy.size);
        if (!tracked) {
            // This copy downloads whatever the GPU wrote there
            coherence_manager.SubtractBufferUntrackedGpuWrite(orig_device_addr, copy.size);
        }
        tracked_flag_offsets.push_back(tracked ? next_flag_offset / sizeof(uint32_t)
                                               : std::numeric_limits<uint64_t>::max());
        if (tracked) {
            if (flag_staging) flag_offsets.push_back(std::numeric_limits<uint64_t>::max());
            if (flag_staging) cpu_copies.emplace_back();
            next_flag_offset += TrackedPages(orig_device_addr, copy.size) * sizeof(uint32_t);
        } else if (differential) {
            flag_offsets.push_back(next_flag_offset / sizeof(uint32_t));
            cpu_copies.push_back({runtime.GetReadbackCpuReference(buffer), copy.src_offset});
            next_flag_offset += Common::DivCeil(copy.size, 65536ULL) * sizeof(uint32_t);
        } else {
            if (flag_staging) flag_offsets.push_back(std::numeric_limits<uint64_t>::max());
            if (flag_staging) cpu_copies.emplace_back();
            runtime.CopyBuffer(download_staging.buffer, buffer, copies, false);
        }
        normalized_copies.push_back(second_copy);
    }
    if (any_tracked) runtime.PostTrackedReadbackBarrier();
    { // TEMP: the bitmap after the readbacks
        std::optional<Async_Buffer> temp_bitmap;
        if (TempTrackVerify() && any_tracked) {
            temp_bitmap = runtime.DownloadStagingBuffer((1U << 17) * sizeof(uint32_t), true);
            runtime.TempCopyBitmap(temp_bitmap->buffer, temp_bitmap->offset);
        }
        temp_bitmaps.emplace_back(std::move(temp_bitmap));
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
        boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& protected_ranges = pending_protected_ranges.emplace_back();
        boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& read_cached_ranges =
            pending_read_cached_ranges.emplace_back();
        const bool protects_read_cached = device_memory.ProtectsReadCachedPages();
        const bool skip_wait = Settings::IsReadbackWaitSkipped() && protects_read_cached;
        pending_downloads_protected =
            skip_wait || (total_size_bytes <= MAX_PROTECTED_DOWNLOAD_BYTES &&
                          protects_read_cached);
        bool mark_read_cached = pending_downloads_protected && !skip_wait;
        VideoCommon::RareReadbacks::Ranges rare_ranges;
        if (pending_downloads_protected) {
            for (const BufferCopy& copy : pending_downloads.back()) {
                protected_ranges.emplace_back(static_cast<DAddr>(copy.src_offset), copy.size);
            }
            // Only the rare ranges wait for the copy. Above the limit, the fence waits instead.
            const uint64_t rare_bytes =
                skip_wait ? VideoCommon::RareReadbacks::CollectRare(
                                {protected_ranges.data(), protected_ranges.size()}, rare_ranges)
                          : 0;
            if (rare_bytes > MAX_PROTECTED_DOWNLOAD_BYTES) [[unlikely]] {
                pending_downloads_protected = false;
                protected_ranges.clear();
            } else if (rare_bytes != 0) [[unlikely]] {
                mark_read_cached = true;
            }
        }
        if (pending_downloads_protected) {
            coherence_manager.ProtectDownloads(Coherence::Manager::ProtectedDomain::Buffer,
                                               protected_ranges);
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
    uint8_t* base = async_buffer->mapped_span.data();
    const size_t base_offset = async_buffer->offset;
    const std::optional<Async_Buffer>& flag_staging = pending_readback_flags.front();
    const std::vector<uint64_t>& flag_offsets = pending_readback_flag_offsets.front();
    const std::vector<Common::ReadbackCpuCopy>& cpu_copies = pending_readback_cpu_copies.front();
    const std::vector<uint64_t>& tracked_flag_offsets = pending_tracked_flag_offsets.front();
    const std::optional<Async_Buffer>& temp_bitmap = temp_bitmaps.front(); // TEMP
    size_t copy_index = 0;
    for (const BufferCopy& copy : downloads) {
        const DAddr device_addr = static_cast<DAddr>(copy.src_offset);
        const uint64_t dst_offset = copy.dst_offset - base_offset;
        const uint8_t* read_mapped_memory = base + dst_offset;
        const uint64_t flag_offset = flag_staging ? flag_offsets[copy_index] : std::numeric_limits<uint64_t>::max();
        if (flag_staging && flag_offset != std::numeric_limits<uint64_t>::max()) {
            const uint32_t* flags = reinterpret_cast<const uint32_t*>(flag_staging->mapped_span.data());
            uint8_t* reference = cpu_copies[copy_index].reference->bytes.get() + cpu_copies[copy_index].offset;
            // Keep the whole GPU snapshot, including cancelled guest bytes. A
            // subsequent unchanged epoch still refers to this exact snapshot.
            for (uint64_t offset = 0, chunk = 0; offset < copy.size; offset += 65536, ++chunk) {
                if (flags[flag_offset + chunk] != 0) {
                    std::memcpy(reference + offset, read_mapped_memory + offset,
                                std::min<uint64_t>(65536, copy.size - offset));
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
            const uint64_t tracked_flags = tracked_flag_offsets[copy_index];
            // TEMP: mode 2 writes tracked copies back whole
            if (tracked_flags == std::numeric_limits<uint64_t>::max() || TempTrackVerifyMode() == 2) {
                device_memory.WriteBlockForGpuReadback(alive_start,
                    &read_mapped_memory[alive_start - device_addr], alive_end - alive_start);
                coherence_manager.Readbacks().Record(alive_start, alive_end - alive_start);
            } else {
                // Pages the GPU did not write still hold in guest memory what it has
                const uint32_t* page_flags =
                    reinterpret_cast<const uint32_t*>(flag_staging->mapped_span.data()) + tracked_flags;
                constexpr uint64_t page_size = 1ULL << WRITE_TRACK_PAGE_BITS;
                const DAddr first_page = device_addr / page_size;
                if (TempTrackVerify()) { // TEMP: unmarked pages whose GPU bytes differ from guest memory
                    static uint64_t checked, missed, marked, cpu_dirty, temp_bit_set, temp_bit_clear, temp_explained, temp_uploaded;
                    static auto last = std::chrono::steady_clock::now();
                    static std::string samples;
                    std::array<uint8_t, 4096> guest;
                    for (DAddr page = alive_start / page_size; page * page_size < alive_end; ++page) {
                        const DAddr start = std::max(alive_start, page * page_size);
                        const DAddr end = std::min(alive_end, (page + 1) * page_size);
                        if (page_flags[page - first_page] != 0) {
                            ++marked;
                            continue;
                        }
                        ++checked;
                        device_memory.ReadBlockUnsafe(start, guest.data(), end - start);
                        const uint8_t* gpu = &read_mapped_memory[start - device_addr];
                        if (std::memcmp(gpu, guest.data(), end - start) == 0) {
                            continue;
                        }
                        if (memory_tracker.IsRegionCpuModified(start, end - start)) {
                            ++cpu_dirty;
                            continue;
                        }
                        ++missed;
                        { // TEMP
                            bool deferred = false;
                            deferred_coarse_writes.ForEachInRange(start, end - start, [&](DAddr, DAddr) { deferred = true; });
                            temp_explained += deferred ? 1 : 0;
                        }
                        if (temp_bitmap) { // TEMP
                            const uint32_t* bits = reinterpret_cast<const uint32_t*>(temp_bitmap->mapped_span.data());
                            ((bits[(page >> 5) & ((1U << 17) - 1)] >> (page & 31)) & 1) ? ++temp_bit_set : ++temp_bit_clear;
                        }
                        if (samples.size() < 1500) {
                            size_t at = 0;
                            while (gpu[at] == guest[at]) ++at;
                            uint32_t gv{}, cv{};
                            std::memcpy(&gv, gpu + (at & ~size_t{3}), 4);
                            std::memcpy(&cv, guest.data() + (at & ~size_t{3}), 4);
                            samples += fmt::format(" [{:x}+{:x} gpu {:08x} guest {:08x}", start, at, gv, cv);
                            if (temp_bitmap) {
                                const uint32_t* bits = reinterpret_cast<const uint32_t*>(temp_bitmap->mapped_span.data());
                                samples += fmt::format(" bit {}", (bits[(page >> 5) & ((1U << 17) - 1)] >> (page & 31)) & 1);
                            }
                            int n = 0;
                            for (const TempTrackBind& b : temp_track_ring) {
                                if (b.size && start >= b.addr && start < b.addr + b.size && n < 3) {
                                    samples += fmt::format(" by {:016x} slot {} base {:x} size {:x};", b.label, b.slot, b.addr, b.size);
                                    ++n;
                                }
                            }
                            for (const auto& u : temp_untracked_ring) {
                                if (u.size && start < u.addr + u.size && u.addr < end && n < 6) {
                                    samples += fmt::format(" untracked {:x}+{:x} from {:x};", u.addr, u.size, u.caller);
                                    ++n;
                                }
                            }
                            samples += "]";
                        }
                    }
                    if (std::chrono::steady_clock::now() - last > std::chrono::seconds(3)) {
                        LOG_INFO(HW_GPU, "TEMP track verify 3 s: anchor {:x} marked {} unmarked {} cpu_dirty {} missed {} (bit set {} clear {}) deferred-store {}{}", reinterpret_cast<uint64_t>(&TempTrackRecord), marked, checked, cpu_dirty, missed, temp_bit_set, temp_bit_clear, temp_explained, samples);
                        checked = missed = marked = cpu_dirty = temp_bit_set = temp_bit_clear = temp_explained = 0;
                        samples.clear();
                        last = std::chrono::steady_clock::now();
                    }
                }
                DAddr run_start = 0;
                DAddr run_end = 0;
                const auto write_run = [&] {
                    if (run_start != run_end) {
                        device_memory.WriteBlockForGpuReadback(
                            run_start, &read_mapped_memory[run_start - device_addr],
                            run_end - run_start);
                        coherence_manager.Readbacks().Record(run_start, run_end - run_start);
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
            // Harvested stores on pages this readback found unwritten are newer than the
            // buffer: upload them, even where a later dispatch keeps the range GPU-modified.
            // Pages written back whole replaced them, as a GPU write would.
            boost::container::small_vector<std::pair<DAddr, uint64_t>, 4> stores_to_upload;
            if (!deferred_coarse_writes.Empty()) {
                if (tracked_flags != std::numeric_limits<uint64_t>::max() &&
                    TempTrackVerifyMode() != 2) {
                    const uint32_t* page_flags =
                        reinterpret_cast<const uint32_t*>(flag_staging->mapped_span.data()) +
                        tracked_flags;
                    constexpr uint64_t page_size = 1ULL << WRITE_TRACK_PAGE_BITS;
                    const DAddr first_page = device_addr / page_size;
                    deferred_coarse_writes.ForEachInRange(
                        alive_start, alive_end - alive_start,
                        [&](DAddr store_start, DAddr store_end) {
                            for (DAddr page = store_start / page_size; page * page_size < store_end;
                                 ++page) {
                                if (page_flags[page - first_page] != 0) {
                                    ++temp_store_marked; // TEMP
                                    continue;
                                }
                                const DAddr from = std::max(store_start, page * page_size);
                                const DAddr to = std::min(store_end, (page + 1) * page_size);
                                stores_to_upload.emplace_back(from, to - from);
                                ++temp_store_up; // TEMP
                            }
                        });
                } else { // TEMP: stores under a whole readback
                    deferred_coarse_writes.ForEachInRange(alive_start, alive_end - alive_start, [&](DAddr a, DAddr b) { temp_store_whole += b - a; });
                }
                deferred_coarse_writes.Subtract(alive_start, alive_end - alive_start);
            }
            async_downloads.Subtract(alive_start, alive_end - alive_start,
                                     [&](DAddr start, DAddr end) {
                const uint64_t size = end - start;
                coherence_manager.RetireBufferDownloadedRange(
                    start, size, [&](DAddr clean_start, DAddr clean_end) {
                        const uint64_t clean_size = clean_end - clean_start;
                        if (CoherenceGranulesActive()) [[unlikely]] {
                            coherence_manager.OnDeviceRange(
                                device_memory, Coherence::Manager::RangeEvent::GuestDownload,
                                clean_start, clean_size);
                        }
                        SubtractGpuModifiedRange(clean_start, clean_size);
                    });
            });
            for (const auto& [store_addr, store_size] : stores_to_upload) {
                WriteMemory(store_addr, store_size);
            }
        });

        ++copy_index;
    }
    async_buffers_death_ring.emplace_back(*async_buffer);
    if (flag_staging) async_buffers_death_ring.emplace_back(*flag_staging);
    if (temp_bitmap) async_buffers_death_ring.emplace_back(*temp_bitmap); // TEMP
    temp_bitmaps.pop_front(); // TEMP
    async_buffers.pop_front();
    pending_downloads.pop_front();
    pending_readback_flags.pop_front();
    pending_readback_flag_offsets.pop_front();
    pending_tracked_flag_offsets.pop_front();
    pending_readback_cpu_copies.pop_front();
    pending_download_ranges.pop_front();
    unprotected_downloads -= pending_unprotected_downloads.front() ? 1 : 0;
    pending_unprotected_downloads.pop_front();
    const boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& released_ranges = pending_protected_ranges.front();
    const boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>& read_cached_ranges =
        pending_read_cached_ranges.front();
    const bool release_read_cached = !read_cached_ranges.empty();
    for (const auto& [addr, size] : read_cached_ranges) {
        device_memory.QueueReadCachedRelease(addr, size);
    }
    if (!released_ranges.empty()) {
        coherence_manager.ReleaseProtectedDownloads(
            Coherence::Manager::ProtectedDomain::Buffer, released_ranges);
        if (release_read_cached) {
            full_read_cached_batches.fetch_sub(1, std::memory_order_release);
        }
    } else if (release_read_cached) {
        full_read_cached_batches.fetch_sub(1, std::memory_order_release);
    }
    pending_protected_ranges.pop_front();
    pending_read_cached_ranges.pop_front();
}

template <class P>
bool BufferCache<P>::IsRegionGpuModified(DAddr addr, size_t size) {
    return coherence_manager.IsBufferRegionGpuModified(addr, size);
}

template <class P>
bool BufferCache<P>::IsGpuModifiedRegionProtected(DAddr addr, size_t size) {
    return coherence_manager.IsBufferGpuModifiedRegionProtected(addr, size);
}

template <class P>
bool BufferCache<P>::IsRegionRegistered(DAddr addr, size_t size) {
    const DAddr end_addr = addr + size;
    const uint64_t page_end = Common::DivCeil(end_addr, CACHING_PAGESIZE);
    for (uint64_t page = addr >> CACHING_PAGEBITS; page < page_end;) {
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
typename BufferCache<P>::IndexRange BufferCache<P>::CurrentIndexRange() const {
    const VideoCommon::IR::DrawArgs& args = ir_draw->command.args;
    return IndexRange{
        .begin = args.index_address,
        .end = args.index_limit,
        .first = args.first,
        .count = args.count,
        .index_bytes = VideoCommon::IR::IndexBytes(args.index_format),
        .format = static_cast<Maxwell::IndexFormat>(args.index_format),
        .topology = static_cast<Maxwell::PrimitiveTopology>(args.topology),
        .inline_indices = ir_draw->command.inline_indices,
    };
}

template <class P>
typename BufferCache<P>::VertexRange BufferCache<P>::CurrentVertexRange() const {
    const VideoCommon::IR::DrawArgs& args = ir_draw->command.args;
    return {static_cast<Maxwell::PrimitiveTopology>(args.topology), args.first, args.count};
}

template <class P>
bool BufferCache<P>::CapturesOutputs() const {
    return ir_draw->transform_feedback->enable != 0;
}

template <class P>
typename BufferCache<P>::CaptureBuffer BufferCache<P>::CurrentCaptureBuffer(uint32_t index) const {
    const VideoCommon::IR::TransformFeedbackBlock::Buffer& buffer =
        ir_draw->transform_feedback->buffers[index];
    return {
        .address = buffer.address,
        .size = static_cast<uint32_t>(buffer.size),
        .is_enabled = buffer.enable != 0,
        .has_outputs = buffer.output_count != 0 || buffer.stride != 0,
    };
}

template <class P>
void BufferCache<P>::BindHostIndexBuffer() {
    const IndexRange indices = CurrentIndexRange();
    if (channel_state->is_index_buffer_sparse) {
        const SparseBinding sparse = SynchronizeSparseBuffer(
            channel_state->index_buffer_sparse_gpu_addr, channel_state->index_buffer.size);
        Buffer& sparse_buffer = slot_buffers[sparse.buffer_id];
        sparse_buffer.MarkUsage(sparse.offset, sparse.size);
        const uint32_t idx_first = current_draw_indirect ? 0u : indices.first;
        const uint32_t idx_count = current_draw_indirect && indices.index_bytes != 0
                                  ? sparse.size / indices.index_bytes
                                  : indices.count;
        runtime.BindIndexBuffer(indices.topology, indices.format, idx_first, idx_count,
                                sparse_buffer, sparse.offset, sparse.size);
        return;
    }
    Buffer& buffer = slot_buffers[channel_state->index_buffer.buffer_id];
    const DAddr address = channel_state->index_buffer.device_addr;
    const uint32_t offset = buffer.Offset(address);
    const uint32_t size = channel_state->index_buffer.size;
    const Bindings::GeometryStamp& stamp = geometry_stamp;
    const uint64_t cur_dirty = cpu_dirty_signal.Value();
    if (indices.inline_indices.empty() &&
        indices.topology != Maxwell::PrimitiveTopology::Quads &&
        indices.topology != Maxwell::PrimitiveTopology::QuadStrip &&
        indices.format != Maxwell::IndexFormat::UnsignedByte &&
        stamp.channel == index_sync_stamp.channel &&
        stamp.frame == index_sync_stamp.frame && stamp.tick == index_sync_stamp.tick &&
        stamp.buffer_binding == index_sync_stamp.buffer_binding &&
        address == index_sync_address && size <= index_sync_size &&
        (cur_dirty == index_sync_dirty || buffer.AllPagesClean()))
        [[likely]] {
        const uint32_t idx_first = current_draw_indirect ? 0u : indices.first;
        const uint32_t idx_count = current_draw_indirect && indices.index_bytes != 0
                                  ? size / indices.index_bytes
                                  : indices.count;
        runtime.BindIndexBuffer(indices.topology, indices.format, idx_first, idx_count, buffer,
                                offset, size);
        return;
    }
    TouchBuffer(buffer, channel_state->index_buffer.buffer_id);
    if constexpr (requires {
                      runtime.BindHostQuadIndexBuffer(std::span<const uint8_t>{}, Maxwell::IndexFormat{},
                                                      uint32_t{}, uint32_t{}, bool{});
                  }) {
        // Quads need their indices rewritten into triangles. The conversion pass ends the
        // render pass, a full attachment store and reload on tilers, and quad-heavy titles
        // (Fast RMX) issue ~150 such draws a frame. Expand indices only the CPU wrote on the
        // host instead. The pass reads `count` indices from the start of the binding.
        constexpr uint64_t HOST_QUAD_LIMIT = static_cast<uint64_t>(256_KiB);
        const bool is_quads = indices.topology == Maxwell::PrimitiveTopology::Quads;
        const bool is_strip = indices.topology == Maxwell::PrimitiveTopology::QuadStrip;
        const uint32_t count = indices.count;
        const uint64_t quad_bytes_64 = uint64_t{count} * uint64_t{indices.index_bytes};
        const DAddr address = channel_state->index_buffer.device_addr;
        if ((is_quads || is_strip) && count >= 4 && !current_draw_indirect &&
            indices.inline_indices.empty() && quad_bytes_64 <= uint64_t{size} &&
            quad_bytes_64 <= HOST_QUAD_LIMIT) {
            const uint32_t quad_bytes = static_cast<uint32_t>(quad_bytes_64);
            if (!(HasGpuModifiedRanges() && MayHaveGpuWrites(address, quad_bytes) &&
                  IsRegionGpuModified(address, quad_bytes))) {
                host_quad_indices.resize_destructive(quad_bytes);
                device_memory.ReadBlockUnsafe(address, host_quad_indices.data(), quad_bytes);
                runtime.BindHostQuadIndexBuffer(
                    std::span<const uint8_t>(host_quad_indices.data(), quad_bytes),
                    indices.format, indices.first, count, is_strip);
                return;
            }
        }
    }
    if constexpr (requires { runtime.BindHostUint8IndexBuffer(std::span<const uint8_t>{}, uint32_t{}, bool{}); }) {
        // Without uint8 index support each such draw needs a conversion pass, which ends the
        // render pass. Widen small index ranges that only the CPU wrote on the host instead.
        // Direct draws read [first, first + count) only; indirect ones may read the whole binding.
        constexpr uint32_t HOST_WIDEN_LIMIT = static_cast<uint32_t>(64_KiB);
        constexpr uint32_t HOST_WIDEN_MAX_BINDING = static_cast<uint32_t>(4_MiB);
        const uint32_t skip = current_draw_indirect ? 0 : std::min(indices.first, size);
        const DAddr address = channel_state->index_buffer.device_addr + skip;
        const uint32_t widen_size =
            current_draw_indirect ? size : std::min(indices.count, size - skip);
        if (indices.format == Maxwell::IndexFormat::UnsignedByte &&
            indices.topology != Maxwell::PrimitiveTopology::Quads &&
            indices.topology != Maxwell::PrimitiveTopology::QuadStrip &&
            indices.inline_indices.empty() && widen_size != 0 &&
            widen_size <= HOST_WIDEN_LIMIT && size <= HOST_WIDEN_MAX_BINDING &&
            runtime.WidensUint8IndicesOnHost() &&
            !(HasGpuModifiedRanges() && MayHaveGpuWrites(address, widen_size) &&
              IsRegionGpuModified(address, widen_size))) {
            host_uint8_indices.resize_destructive(widen_size);
            device_memory.ReadBlockUnsafe(address, host_uint8_indices.data(), widen_size);
            runtime.BindHostUint8IndexBuffer(
                std::span<const uint8_t>(host_uint8_indices.data(), widen_size), skip,
                RestartsPrimitives());
            return;
        }
    }
    if (!indices.inline_indices.empty()) [[unlikely]] {
        Async_Buffer upload_staging = runtime.UploadStagingBuffer(size);
        std::array<BufferCopy, 1> copies{
            {BufferCopy{.src_offset = upload_staging.offset, .dst_offset = 0, .size = size}}};
        std::memcpy(upload_staging.mapped_span.data(),
                    indices.inline_indices.data(), size);
        runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true);
        buffer.MarkUsage(offset, size);
        index_sync_stamp = {};
        channel_state->index_source.synced_write_version = 0;
    } else {
        const DAddr address = channel_state->index_buffer.device_addr;
        BufferCacheChannelInfo::IndexSource& isrc = channel_state->index_source;
        const bool clean = buffer.AllPagesClean() ||
                           (isrc.synced_write_version == buffer.WriteVersion() &&
                            isrc.synced_addr == address && size <= isrc.synced_size);
        if (!clean) [[unlikely]] {
            SynchronizeBuffer(buffer, address, size);
            if (isrc.synced_write_version == buffer.WriteVersion() && isrc.synced_addr == address) {
                isrc.synced_size = std::max(isrc.synced_size, size);
            } else {
                isrc.synced_addr = address;
                isrc.synced_size = size;
                isrc.synced_write_version = buffer.WriteVersion();
            }
            buffer.MarkUsage(offset, size);
            index_sync_stamp = geometry_stamp;
            index_sync_address = address;
            index_sync_size = size;
            index_sync_dirty = cur_dirty;
        } else {
            const bool same_stamp = stamp.channel == index_sync_stamp.channel &&
                                    stamp.frame == index_sync_stamp.frame &&
                                    stamp.tick == index_sync_stamp.tick &&
                                    stamp.buffer_binding == index_sync_stamp.buffer_binding &&
                                    address == index_sync_address;
            if (!same_stamp || size > index_sync_size) {
                buffer.MarkUsage(offset, size);
                index_sync_stamp = stamp;
                index_sync_address = address;
                index_sync_size = same_stamp ? std::max(index_sync_size, size) : size;
                index_sync_dirty = cur_dirty;
            } else {
                index_sync_dirty = cur_dirty;
            }
        }
    }
    const uint32_t idx_first = current_draw_indirect ? 0u : indices.first;
    const uint32_t idx_count = current_draw_indirect && indices.index_bytes != 0
                              ? size / indices.index_bytes
                              : indices.count;
    runtime.BindIndexBuffer(indices.topology, indices.format, idx_first, idx_count, buffer, offset,
                            size);
}

template <class P>
void BufferCache<P>::BindHostVertexBuffers() {
    using Flags = Tegra::Engines::Maxwell3D::DirtyState::Flags;
    Flags& flags = maxwell3d->dirty.flags;
    // Set when the command buffer state was invalidated, also by a submission during a sync below
    const auto flagged_mask = [&flags]() -> uint32_t {
        if (!flags[Dirty::VertexBuffers]) [[likely]] {
            return 0;
        }
        return static_cast<uint32_t>(
            ((flags >> Dirty::VertexBuffer0) & Flags{(uint64_t{1} << NUM_VERTEX_BUFFERS) - 1})
                .to_ullong());
    };
    uint32_t dirty_mask = channel_state->dirty_vertex_buffers_mask | flagged_mask();
    channel_state->dirty_vertex_buffers_mask = 0;
    const uint32_t active_mask = channel_state->active_vertex_buffers_mask;

    const auto sync_vb = [&](uint32_t index, const Binding& binding, Buffer& buffer) {
        if (buffer.AllPagesClean()) [[likely]] {
            return;
        }
        BufferCacheChannelInfo::VertexSource& vsrc = channel_state->vertex_sources[index];
        if (vsrc.synced_write_version == buffer.WriteVersion() &&
            vsrc.synced_addr == binding.device_addr && vsrc.synced_size == binding.size) [[likely]] {
            return;
        }
        SynchronizeBuffer(buffer, binding.device_addr, binding.size);
        vsrc.synced_addr = binding.device_addr;
        vsrc.synced_size = binding.size;
        vsrc.synced_write_version = buffer.WriteVersion();
    };

    const uint64_t cur_dirty = cpu_dirty_signal.Value();
    if (dirty_mask == 0) {
        const bool same_touch = vertex_touch_channel == channel_state &&
                                vertex_touch_frame == geometry_stamp.frame &&
                                vertex_touch_tick == geometry_stamp.tick &&
                                vertex_touch_binding == geometry_stamp.buffer_binding;
        if (same_touch) {
            if (vertex_touch_dirty == cur_dirty) [[likely]] {
                return;
            }
            for (uint32_t left = active_mask; left != 0; left &= left - 1) {
                const uint32_t index = static_cast<uint32_t>(std::countr_zero(left));
                const Binding& binding = channel_state->vertex_buffers[index];
                sync_vb(index, binding, slot_buffers[binding.buffer_id]);
            }
            vertex_touch_dirty = cur_dirty;
        } else {
            for (uint32_t left = active_mask; left != 0; left &= left - 1) {
                const uint32_t index = static_cast<uint32_t>(std::countr_zero(left));
                const Binding& binding = channel_state->vertex_buffers[index];
                Buffer& buffer = slot_buffers[binding.buffer_id];
                TouchBuffer(buffer, binding.buffer_id);
                sync_vb(index, binding, buffer);
                if constexpr (requires(Buffer& b) { b.TouchUsageTick(); }) {
                    if (binding.size <= 256_KiB) {
                        buffer.MarkUsage(buffer.Offset(binding.device_addr), binding.size);
                    } else {
                        buffer.TouchUsageTick();
                    }
                }
            }
            vertex_touch_channel = channel_state;
            vertex_touch_frame = geometry_stamp.frame;
            vertex_touch_tick = geometry_stamp.tick;
            vertex_touch_binding = geometry_stamp.buffer_binding;
            vertex_touch_dirty = cur_dirty;
        }
        dirty_mask = flagged_mask();
        if (dirty_mask == 0) [[likely]] {
            return;
        }
    }

    for (uint32_t left = active_mask; left != 0; left &= left - 1) {
        const uint32_t index = static_cast<uint32_t>(std::countr_zero(left));
        const Binding& binding = channel_state->vertex_buffers[index];
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        sync_vb(index, binding, buffer);
        if (((dirty_mask >> index) & 1U) == 0) {
            if constexpr (requires(Buffer& b) { b.TouchUsageTick(); }) {
                if (binding.size <= 256_KiB) {
                    buffer.MarkUsage(buffer.Offset(binding.device_addr), binding.size);
                } else {
                    buffer.TouchUsageTick();
                }
            }
        }
    }
    // A submission during the syncs left the new command buffer without vertex buffers
    dirty_mask |= flagged_mask();
    const uint32_t min_index = static_cast<uint32_t>(std::countr_zero(dirty_mask));
    const uint32_t max_index = 32U - static_cast<uint32_t>(std::countl_zero(dirty_mask));

    HostBindings<typename P::Buffer> host_bindings;
    host_bindings.min_index = min_index;
    host_bindings.max_index = max_index;
    for (uint32_t index = min_index; index < max_index; ++index) {
        flags[Dirty::VertexBuffer0 + index] = false;

        const Binding& binding = channel_state->vertex_buffers[index];
        Buffer& buffer = slot_buffers[binding.buffer_id];

        const uint32_t stride = VertexStride(index);
        const uint32_t offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, binding.size);

        host_bindings.buffers.push_back(&buffer);
        host_bindings.offsets.push_back(offset);
        host_bindings.sizes.push_back(binding.size);
        host_bindings.strides.push_back(stride);
    }
    runtime.BindVertexBuffers(host_bindings);
    vertex_touch_channel = channel_state;
    vertex_touch_frame = geometry_stamp.frame;
    vertex_touch_tick = geometry_stamp.tick;
    vertex_touch_binding = geometry_stamp.buffer_binding;
    vertex_touch_dirty = cur_dirty;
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
    ForEachEnabledBit(channel_state->enabled_uniform_buffer_masks[stage],
                      [&](uint32_t index) { BindHostGraphicsUniformBuffer(stage, index); });
}

template <class P>
bool BufferCache<P>::BindHostGraphicsUniformBuffer(size_t stage, uint32_t index) {
    const bool ephemeral = BindHostGraphicsUniformBufferData(stage, index);
    uint32_t& mask = channel_state->ephemeral_uniform_masks[stage];
    mask = ephemeral ? (mask | (1U << index)) : (mask & ~(1U << index));
    return ephemeral;
}

template <class P>
bool BufferCache<P>::BindHostGraphicsUniformBufferData(size_t stage, uint32_t index) {
    const Binding& binding = channel_state->uniform_buffers[stage][index];
    const DAddr device_addr = binding.device_addr;
    const uint32_t size = std::min(binding.size, (*channel_state->uniform_buffer_sizes)[stage][index]);
    const bool rewritten_every_draw = size <= channel_state->uniform_buffer_skip_cache_size;
    const bool gpu_modified = HasGpuModifiedRanges() && MayHaveGpuWrites(device_addr, size) &&
                              IsRegionGpuModified(device_addr, size);
    const bool in_place = guest_ram_imported && binding.buffer_id != NULL_BUFFER_ID &&
                          !rewritten_every_draw && !gpu_modified &&
                          !device_memory.IsExcludedFromInPlace(device_addr, size);
    if (in_place) {
        if (const uint8_t* const pointer = device_memory.GetSpan(device_addr, size);
            pointer && runtime.BindHostMappedUniformBuffer(pointer, size)) {
            device_memory.HoldInPlaceRead(device_addr, size, runtime.CurrentTick());
            return true;
        }
    }
    Buffer& buffer = slot_buffers[binding.buffer_id];
    TouchBuffer(buffer, binding.buffer_id);
    // A CPU-written uniform range that an earlier draw of this frame uses cannot be
    // uploaded ahead of the render pass. Stream a copy instead of ending the pass.
    const bool stream_modified_uniform = !rewritten_every_draw && !gpu_modified &&
        binding.buffer_id != NULL_BUFFER_ID && !buffer.AllPagesClean() &&
        runtime.ShouldStreamUniformBuffer(buffer, buffer.Offset(device_addr), size) &&
        memory_tracker.IsRegionCpuModified(device_addr, size);
    const bool use_fast_buffer = binding.buffer_id != NULL_BUFFER_ID &&
                                 (rewritten_every_draw || stream_modified_uniform) &&
                                 !gpu_modified;
    if (use_fast_buffer) {
        if constexpr (UniformPrefetchable<Runtime>) {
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
                return true;
            }
        }
        if constexpr (StreamUniformReusable<Runtime>) {
            if (uniform_stream_reuse.Bind(runtime, device_memory, stage, index, device_addr,
                                          size)) {
                return true;
            }
        }
        const std::span<uint8_t> span = runtime.BindMappedUniformBuffer(size);
        device_memory.ReadBlockUnsafe(device_addr, span.data(), size);
        return true;
    }
    const bool sync_cached = SynchronizeBuffer(buffer, device_addr, size);
    if (sync_cached) {
        ++channel_state->uniform_cache_hits[0];
    }
    ++channel_state->uniform_cache_shots[0];

    const uint32_t offset = buffer.Offset(device_addr);
    buffer.MarkUsage(offset, size);
    runtime.BindUniformBuffer(buffer, offset, size);
    return false;
}

template <class P>
void BufferCache<P>::BindHostGraphicsStorageBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](uint32_t index) {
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
            runtime.BindStorageBuffer(sparse_buffer, sparse.offset, sparse.size, is_written);
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const uint32_t size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const uint32_t offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, size);

        if (is_written) {
            if (track_writes) {
                MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, false, 2);
            } else {
                MarkWrittenWithoutReadback(binding.buffer_id, binding.device_addr, size);
            }
        }

        runtime.BindStorageBuffer(buffer, offset, size, is_written);
    });
}

template <class P>
void BufferCache<P>::BindHostGraphicsTextureBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](uint32_t index) {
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
        const uint32_t size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const bool is_written = ((channel_state->written_texture_buffers[stage] >> index) & 1) != 0;
        if (is_written) {
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, false, 3);
        }

        const uint32_t offset = buffer.Offset(binding.device_addr);
        const PixelFormat format = binding.format;
        buffer.MarkUsage(offset, size);
        runtime.BindTextureBuffer(buffer, offset, size, format);
    });
}

template <class P>
void BufferCache<P>::BindHostTransformFeedbackBuffers() {
    if (!CapturesOutputs()) {
        return;
    }
    HostBindings<typename P::Buffer> host_bindings;
    for (uint32_t index = 0; index < NUM_TRANSFORM_FEEDBACK_BUFFERS; ++index) {
        const Binding& binding = channel_state->transform_feedback_buffers[index];
        if (!CurrentCaptureBuffer(index).has_outputs) {
            break;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const uint32_t size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, false, 4);

        const uint32_t offset = buffer.Offset(binding.device_addr);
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
    ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](uint32_t index) {
        const Binding& binding = channel_state->compute_uniform_buffers[index];
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const uint32_t size =
            std::min(binding.size, (*channel_state->compute_uniform_buffer_sizes)[index]);
        // A private read-only snapshot avoids overwriting a live uniform and the
        // ordered page upload that this would otherwise require. Leave the cache
        // dirty for other consumers. GPU writes and pending query results must
        // still be resolved against the original buffer.
        const uint32_t offset = buffer.Offset(binding.device_addr);
        if constexpr (requires { runtime.ShouldStreamComputeUniform(buffer, offset, size); }) {
            if (binding.buffer_id != NULL_BUFFER_ID && !binding.is_sparse && !buffer.AllPagesClean() &&
                runtime.ShouldStreamComputeUniform(buffer, offset, size) &&
                memory_tracker.IsRegionCpuModified(binding.device_addr, size) &&
                !IsRegionGpuModified(binding.device_addr, size)) {
                gpu_written_results.clear();
                device_memory.GpuWrittenResults(binding.device_addr, size, gpu_written_results);
                if (gpu_written_results.empty()) {
                    const std::span<uint8_t> data = runtime.BindMappedUniformBuffer(size);
                    device_memory.ReadBlockUnsafe(binding.device_addr, data.data(), size);
                    return;
                }
            }
        }
        SynchronizeBuffer(buffer, binding.device_addr, size);
        buffer.MarkUsage(offset, size);
        runtime.BindUniformBuffer(buffer, offset, size);
    });
}

template <class P>
void BufferCache<P>::BindHostComputeStorageBuffers() {
    uint32_t write_slot = 0;
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](uint32_t index) {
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
            runtime.BindStorageBuffer(sparse_buffer, sparse.offset, sparse.size, is_written);
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        const uint32_t size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const uint32_t offset = buffer.Offset(binding.device_addr);
        buffer.MarkUsage(offset, size);

        if (is_written) {
            const bool tracked = SetWriteTrackingSlot(write_slot++, binding.device_addr, 1);
            if (tracked) {
                TempTrackRecord(binding.device_addr, size, write_slot - 1); // TEMP
            }
            if (track_writes) {
                MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, tracked, 5);
            } else {
                MarkWrittenWithoutReadback(binding.buffer_id, binding.device_addr, size);
            }
        }

        runtime.BindStorageBuffer(buffer, offset, size, is_written);
    });
}

template <class P>
void BufferCache<P>::BindHostComputeTextureBuffers() {
    // Slots of written image buffers follow those of written storage buffers
    uint32_t write_slot = static_cast<uint32_t>(std::popcount(channel_state->enabled_compute_storage_buffers &
                                                    channel_state->written_compute_storage_buffers));
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](uint32_t index) {
        const TextureBufferBinding& binding = channel_state->compute_texture_buffers[index];
        const bool is_written =
            ((channel_state->written_compute_texture_buffers >> index) & 1) != 0;
        const uint32_t slot = is_written ? write_slot++ : 0;
        if (binding.is_sparse) {
            const SparseBinding sparse =
                SynchronizeSparseBuffer(binding.sparse_gpu_addr, binding.size);
            slot_buffers[sparse.buffer_id].MarkUsage(sparse.offset, sparse.size);
            runtime.BindTextureBuffer(slot_buffers[sparse.buffer_id], sparse.offset, sparse.size,
                                      binding.format);
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const uint32_t size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        if (is_written) {
            // A null or unmapped image buffer has no format to size its texels with
            const bool tracked =
                binding.device_addr != 0 && binding.format != PixelFormat::Invalid &&
                SetWriteTrackingSlot(slot, binding.device_addr,
                                     VideoCore::Surface::BytesPerBlock(binding.format));
            if (tracked) {
                TempTrackRecord(binding.device_addr, size, 100 + slot); // TEMP
            }
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size, tracked, 6);
        }

        const uint32_t offset = buffer.Offset(binding.device_addr);
        const PixelFormat format = binding.format;
        buffer.MarkUsage(offset, size);
        runtime.BindTextureBuffer(buffer, offset, size, format);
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
void BufferCache<P>::DoUpdateComputeBuffers(const VideoCommon::IR::ComputeCommand& command) {
    ++sparse_bind_tick;
    has_bound_sparse = false;
    has_written_sparse = false;
    BufferOperations([&]() {
        UpdateComputeUniformBuffers(command);
        UpdateComputeStorageBuffers();
        UpdateComputeTextureBuffers();
    });
}

template <class P>
void BufferCache<P>::UpdateIndexBuffer() {
    // We have to check for the dirty flags and index count
    // The index count is currently changed without updating the dirty flags
    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (!flags[Dirty::IndexBuffer]) {
        return;
    }
    flags[Dirty::IndexBuffer] = false;
    channel_state->is_index_buffer_sparse = false;
    const IndexRange indices = CurrentIndexRange();
    if (!indices.inline_indices.empty()) [[unlikely]] {
        uint32_t inline_index_size = static_cast<uint32_t>(indices.inline_indices.size());
        uint32_t buffer_size = Common::AlignUp(inline_index_size, CACHING_PAGESIZE);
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
        // The next guest range must not find the inline buffer as its own
        channel_state->index_source = {};
        return;
    }

    const GPUVAddr gpu_addr_begin = indices.begin;
    const GPUVAddr gpu_addr_end = indices.end;
    const uint32_t address_size = static_cast<uint32_t>(gpu_addr_end - gpu_addr_begin);
    const uint32_t draw_size = (indices.count + indices.first) * indices.index_bytes;
    const uint32_t size = std::min(address_size, draw_size);
    const uint64_t mapping_generation = gpu_memory->MappingGeneration();
    const uint64_t binding_value = binding_signal.Value();
    BufferCacheChannelInfo::IndexSource& source = channel_state->index_source;
    if (size != 0 && !channel_state->is_index_buffer_sparse &&
        channel_state->index_buffer.buffer_id != NULL_BUFFER_ID &&
        source.begin == gpu_addr_begin && size <= source.continuous_size &&
        source.mapping_generation == mapping_generation &&
        source.binding_signal == binding_value) [[likely]] {
        channel_state->index_buffer.size = size;
        return;
    }
    uint32_t continuous_size = size;
    const std::optional<DAddr> device_addr =
        size != 0 ? gpu_memory->GpuToCpuAddressClamped(gpu_addr_begin, continuous_size)
                  : std::nullopt;
    if (size == 0 || !device_addr) {
        channel_state->index_buffer = NULL_BINDING;
        source = {};
        return;
    }
    if (continuous_size < size) [[unlikely]] {
        UpdateSparseBuffer(gpu_addr_begin, size);
        channel_state->is_index_buffer_sparse = true;
        channel_state->index_buffer_sparse_gpu_addr = gpu_addr_begin;
        channel_state->index_buffer = Binding{
            .device_addr = *device_addr,
            .size = size,
            .buffer_id = BufferId{},
        };
        source = {};
        return;
    }
    BufferId buffer_id = channel_state->index_buffer.buffer_id;
    if (buffer_id == NULL_BUFFER_ID || source.binding_signal != binding_value ||
        !slot_buffers[buffer_id].IsInBounds(*device_addr, size)) {
        buffer_id = FindBuffer(*device_addr, size);
        source.synced_write_version = 0;
    }
    channel_state->index_buffer = Binding{
        .device_addr = *device_addr,
        .size = size,
        .buffer_id = buffer_id,
    };
    const bool same_range = source.begin == gpu_addr_begin &&
                            source.mapping_generation == mapping_generation &&
                            source.binding_signal == binding_value;
    source.begin = gpu_addr_begin;
    source.continuous_size = same_range ? std::max(source.continuous_size, size) : size;
    source.mapping_generation = mapping_generation;
    source.binding_signal = binding_signal.Value();
}

template <class P>
void BufferCache<P>::UpdateVertexBuffers() {
    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (!maxwell3d->dirty.flags[Dirty::VertexBuffers]) {
        return;
    }
    flags[Dirty::VertexBuffers] = false;

    using Flags = Tegra::Engines::Maxwell3D::DirtyState::Flags;
    const Flags buffers = (flags >> Dirty::VertexBuffer0) & Flags{(uint64_t{1} << NUM_VERTEX_BUFFERS) - 1};
    const uint32_t mask = static_cast<uint32_t>(buffers.to_ullong());
    channel_state->dirty_vertex_buffers_mask |= mask;
    for (uint32_t left = mask; left != 0; left &= left - 1) {
        UpdateVertexBuffer(static_cast<uint32_t>(std::countr_zero(left)));
    }
}

template <class P>
void BufferCache<P>::UpdateVertexBuffer(uint32_t index) {
    if (!maxwell3d->dirty.flags[Dirty::VertexBuffer0 + index]) {
        return;
    }
    const VideoCommon::IR::VertexBuffersBlock::Buffer& range =
        ir_draw->vertex_buffers->buffers[index];
    if (VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify) {
        // A stream enabled at address 0 is no buffer either way
        const Maxwell::VertexStream& array = maxwell3d->regs.vertex_streams[index];
        const GPUVAddr reg_begin = array.Address();
        const GPUVAddr reg_end = reg_begin + maxwell3d->VertexStreamSize(index);
        const bool reg_enabled = array.enable != 0;
        if (range.stride != array.stride ||
            (range.address != 0 && (!reg_enabled || range.address != reg_begin ||
                                    range.address + range.size != reg_end)) ||
            (range.address == 0 && reg_enabled && reg_begin != 0)) {
            VideoCommon::IR::ReportBackendMismatch(VideoCommon::IR::BlockKind::VertexBuffers);
        }
    }
    const uint32_t stride = range.stride;
    const bool enabled = range.address != 0;
    const GPUVAddr gpu_addr_begin = range.address;
    const GPUVAddr gpu_addr_end = range.address + range.size;
    // Rebasing a vertex buffer does not change its input layout. On Vulkan devices
    // without extended dynamic state, only a changed stride requires a refresh.
    if (runtime.NeedsVertexInputStrideTracking()) {
        runtime.NotifyVertexBufferStride(index, stride, maxwell3d->dirty.flags);
    }
    if (!enabled) {
        channel_state->vertex_buffers[index] = NULL_BINDING;
        channel_state->active_vertex_buffers_mask &= ~(1U << index);
        channel_state->dirty_vertex_buffers_mask &= ~(1U << index);
        channel_state->vertex_sources[index] = {};
        maxwell3d->dirty.flags[Dirty::VertexBuffer0 + index] = false;
        return;
    }
    const uint32_t address_size = static_cast<uint32_t>(gpu_addr_end - gpu_addr_begin);
    const uint64_t mapping_generation = gpu_memory->MappingGeneration();
    const uint64_t binding_value = binding_signal.Value();
    BufferCacheChannelInfo::VertexSource& source = channel_state->vertex_sources[index];
    Binding& existing = channel_state->vertex_buffers[index];
    if (address_size != 0 && existing.buffer_id != NULL_BUFFER_ID &&
        source.address == gpu_addr_begin && source.size == address_size &&
        source.mapping_generation == mapping_generation &&
        source.binding_signal == binding_value) {
        channel_state->active_vertex_buffers_mask |= 1U << index;
        return;
    }
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr_begin);
    uint32_t size = address_size; // TODO: Analyze stride and number of vertices
    if (size == 0 || !device_addr) {
        existing = NULL_BINDING;
        channel_state->active_vertex_buffers_mask &= ~(1U << index);
        source = {};
        return;
    }
    if (!gpu_memory->IsWithinGPUAddressRange(gpu_addr_end) || size >= 64_MiB) {
        size = static_cast<uint32_t>(gpu_memory->MaxContinuousRange(gpu_addr_begin, size));
    }
    BufferId buffer_id = existing.buffer_id;
    if (buffer_id == NULL_BUFFER_ID || source.binding_signal != binding_value ||
        !slot_buffers[buffer_id].IsInBounds(*device_addr, size)) {
        buffer_id = FindBuffer(*device_addr, size);
        source.synced_write_version = 0;
    }
    existing = Binding{
        .device_addr = *device_addr,
        .size = size,
        .buffer_id = buffer_id,
    };
    if (buffer_id != NULL_BUFFER_ID && size != 0) {
        channel_state->active_vertex_buffers_mask |= 1U << index;
    } else {
        channel_state->active_vertex_buffers_mask &= ~(1U << index);
    }
    source.address = gpu_addr_begin;
    source.size = address_size;
    source.mapping_generation = mapping_generation;
    source.binding_signal = binding_signal.Value();
}

template <class P>
void BufferCache<P>::UpdateDrawIndirect() {
    const uint64_t mapping_generation = gpu_memory->MappingGeneration();
    const uint64_t binding_value = binding_signal.Value();
    const auto update = [this, mapping_generation, binding_value](
                            GPUVAddr gpu_addr, size_t size_bytes, Binding& binding,
                            BufferCacheChannelInfo::IndirectSource& source) {
        const uint32_t size = static_cast<uint32_t>(size_bytes);
        const bool valid_buffer = source.binding_signal == binding_value;
        if (valid_buffer && source.address == gpu_addr &&
            source.mapping_generation == mapping_generation && binding.size == size &&
            binding.buffer_id && binding.buffer_id != NULL_BUFFER_ID) [[likely]] {
            return;
        }
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        if (!device_addr) {
            source = {.address = gpu_addr,
                      .mapping_generation = mapping_generation,
                      .binding_signal = binding_value};
            binding = NULL_BINDING;
            return;
        }
        BufferId buffer_id{};
        if (valid_buffer && binding.buffer_id && binding.buffer_id != NULL_BUFFER_ID &&
            slot_buffers[binding.buffer_id].IsInBounds(*device_addr, size)) {
            buffer_id = binding.buffer_id;
        } else {
            buffer_id = FindBuffer(*device_addr, size);
        }
        source = {.address = gpu_addr,
                  .mapping_generation = mapping_generation,
                  .binding_signal = binding_value};
        binding = Binding{
            .device_addr = *device_addr,
            .size = size,
            .buffer_id = buffer_id,
        };
    };
    if (current_draw_indirect->include_count) {
        update(current_draw_indirect->count_start_address, sizeof(uint32_t),
               channel_state->count_buffer_binding, channel_state->count_buffer_source);
    }
    update(current_draw_indirect->indirect_start_address, current_draw_indirect->buffer_size,
           channel_state->indirect_buffer_binding, channel_state->indirect_buffer_source);
}

template <class P>
void BufferCache<P>::UpdateUniformBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_uniform_buffer_masks[stage], [&](uint32_t index) {
        Binding& binding = channel_state->uniform_buffers[stage][index];
        if (!binding.buffer_id) {
            binding.buffer_id = FindBuffer(binding.device_addr, binding.size);
        }
    });
}

template <class P>
void BufferCache<P>::UpdateStorageBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](uint32_t index) {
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
    ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](uint32_t index) {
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
    if (!CapturesOutputs()) {
        return;
    }
    for (uint32_t index = 0; index < NUM_TRANSFORM_FEEDBACK_BUFFERS; ++index) {
        UpdateTransformFeedbackBuffer(index);
    }
}

template <class P>
void BufferCache<P>::UpdateTransformFeedbackBuffer(uint32_t index) {
    const CaptureBuffer capture = CurrentCaptureBuffer(index);
    const GPUVAddr gpu_addr = capture.address;
    uint32_t size = capture.size;
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    // The size register is signed: a negative size read as unsigned asks for a buffer of nearly
    // 4 GiB (Metroid Prime Remastered's Morph Ball). Keep a large binding to the range mapped
    // linearly from its start.
    if (capture.is_enabled && device_addr &&
        (!gpu_memory->IsWithinGPUAddressRange(gpu_addr + size) || size >= 64_MiB)) {
        size = static_cast<uint32_t>(gpu_memory->MaxContinuousRange(gpu_addr, size));
    }
    if (!capture.is_enabled || size == 0 || !device_addr) {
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
void BufferCache<P>::UpdateComputeUniformBuffers(
    const VideoCommon::IR::ComputeCommand& launch_desc) {
    ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](uint32_t index) {
        Binding& binding = channel_state->compute_uniform_buffers[index];
        binding = NULL_BINDING;
        if (launch_desc.Enabled(index)) {
            uint32_t size = launch_desc.constant_buffer_sizes[index];
            const std::optional<DAddr> device_addr =
                gpu_memory->GpuToCpuAddressClamped(launch_desc.constant_buffer_addresses[index], size);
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
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](uint32_t index) {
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
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](uint32_t index) {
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
void BufferCache<P>::MarkWrittenBuffer(BufferId buffer_id, DAddr device_addr, uint32_t size,
                                       bool tracked, int temp_site) {
    if (buffer_id == NULL_BUFFER_ID) {
        return;
    }
    { // TEMP written bytes by site
        static std::array<uint64_t, 8> bytes{}, calls{}; static auto last = std::chrono::steady_clock::now();
        bytes[temp_site & 7] += tracked ? 0 : size; ++calls[temp_site & 7];
        if (std::chrono::steady_clock::now() - last > std::chrono::seconds(3)) {
            LOG_INFO(HW_GPU, "TEMP untracked writes skip={} by site KiB/calls: 0:{}/{} 1:{}/{} 2:{}/{} 3:{}/{} 4:{}/{} 5:{}/{} 6:{}/{}",
                     Settings::IsUntrackedStoreReadbackSkipped(), bytes[0] >> 10, calls[0], bytes[1] >> 10, calls[1], bytes[2] >> 10, calls[2], bytes[3] >> 10, calls[3],
                     bytes[4] >> 10, calls[4], bytes[5] >> 10, calls[5], bytes[6] >> 10, calls[6]);
            bytes = {}; calls = {}; last = std::chrono::steady_clock::now();
        }
    }
    if (!tracked) {
        AddUntrackedGpuWrite(device_addr, size);
        if (temp_site == 5) { // TEMP: untracked compute bytes by program
            static std::unordered_map<uint64_t, uint64_t> by_label; static auto last = std::chrono::steady_clock::now();
            by_label[temp_compute_label] += size;
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(3)) {
                std::vector<std::pair<uint64_t, uint64_t>> v(by_label.begin(), by_label.end());
                std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
                std::string out;
                for (size_t i = 0; i < v.size() && i < 8; ++i) out += fmt::format(" {:016x}:{}KiB", v[i].first, v[i].second >> 10);
                LOG_INFO(HW_GPU, "TEMP untracked compute by label:{}", out);
                by_label.clear(); last = std::chrono::steady_clock::now();
            }
        }
    }
    device_memory.InvalidateNativeReadRegion(device_addr, size);
    MarkRegionAsGpuModified(device_addr, size);
    AddGpuModifiedRange(device_addr, size);
    AddUncommittedGpuModifiedRange(device_addr, size);
    MarkWrittenWithoutReadback(buffer_id, device_addr, size);
}

template <class P>
void BufferCache<P>::MarkWrittenWithoutReadback(BufferId buffer_id, DAddr device_addr, uint32_t size) {
    if (buffer_id == NULL_BUFFER_ID) {
        return;
    }
    runtime.MarkHostWrite(slot_buffers[buffer_id]);
    MarkBufferContentChanged(slot_buffers[buffer_id], device_addr, size);
}

template <class P>
void BufferCache<P>::SetComputeWriteTracking(uint32_t slots) {
    compute_write_tracking_slots = std::min(slots, MAX_WRITE_TRACK_SLOTS);
    compute_write_tracking.fill(WRITE_TRACK_DISABLED);
}

template <class P>
bool BufferCache<P>::SetWriteTrackingSlot(uint32_t slot, DAddr device_addr, uint32_t texel_size) {
    // The bitmap covers the device address space, with the page offset in 16 bits
    static_assert(Core::DEVICE_PAGESIZE == (1ULL << WRITE_TRACK_PAGE_BITS));
    if (slot >= compute_write_tracking_slots || device_addr == 0 ||
        (device_addr >> 34) != 0 || !std::has_single_bit(texel_size)) {
        return false;
    }
    compute_write_tracking[slot * 2] = static_cast<uint32_t>(device_addr >> WRITE_TRACK_PAGE_BITS);
    compute_write_tracking[slot * 2 + 1] =
        static_cast<uint32_t>(device_addr & (Core::DEVICE_PAGESIZE - 1)) |
        (static_cast<uint32_t>(std::countr_zero(texel_size)) << 16);
    return true;
}

template <class P>
BufferId BufferCache<P>::FindBuffer(DAddr device_addr, uint32_t size) {
    const uint64_t page = device_addr >> CACHING_PAGEBITS;
    if (device_addr == 0 || size == 0 || page >= page_table.size() ||
        size > (static_cast<uint64_t>(page_table.size()) << CACHING_PAGEBITS) - device_addr) {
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
                                                                       uint32_t wanted_size) {
    static constexpr int STREAM_LEAP_THRESHOLD = 16;
    boost::container::small_vector<BufferId, 16> overlap_ids;
    boost::container::small_vector<BufferId, 2> cut_ids;
    DAddr begin = device_addr;
    DAddr end = device_addr + wanted_size;
    const DAddr wanted_begin = begin;
    const DAddr wanted_end = end;
    // Do not chain a >=128 MiB buffer from an earlier frame that shares at most one caching
    // page with the wanted range; download and delete it instead to prevent multi-GiB growth.
    static constexpr uint64_t CHAIN_LIMIT = 128_MiB;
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
    boost::container::small_vector<BufferCopy, 1> copies;
    const size_t dst_base_offset = overlap.CpuAddr() - new_buffer.CpuAddr();
    copies.push_back(BufferCopy{
        .src_offset = 0,
        .dst_offset = dst_base_offset,
        .size = overlap.SizeBytes(),
    });
    new_buffer.MarkUsage(copies[0].dst_offset, copies[0].size);
    runtime.CopyBuffer(new_buffer, overlap, copies, true);
}

template <class P>
BufferId BufferCache<P>::CreateBuffer(DAddr device_addr, uint32_t wanted_size) {
    DAddr device_addr_end = Common::AlignUp(device_addr + wanted_size, CACHING_PAGESIZE);
    device_addr = Common::AlignDown(device_addr, CACHING_PAGESIZE);
    wanted_size = static_cast<uint32_t>(device_addr_end - device_addr);
    OverlapResult overlap = ResolveOverlaps(device_addr, wanted_size);
    const uint64_t expected_page_table_gen = page_table_generation;

    // Transactional preparation: prepare the replacement buffer before mutating page_table or
    // retiring existing allocations. On any failure (e.g. OOM or generation mismatch), unpick
    // all candidate overlaps and retire the uncommitted replacement without publishing it.
    bool settled = false;
    BufferId new_buffer_id{};
    const auto rollback = [&] {
        const auto unpick = [this](BufferId id) {
            // A page table change may have deleted a candidate
            if (slot_buffers.contains(id)) {
                slot_buffers[id].Unpick();
            }
        };
        std::ranges::for_each(overlap.ids, unpick);
        std::ranges::for_each(overlap.cut, unpick);
        if (new_buffer_id) {
            const uint64_t retired_bytes = slot_buffers[new_buffer_id].SizeBytes();
            delayed_destruction_ring.Push(std::move(slot_buffers[new_buffer_id]), retired_bytes);
            slot_buffers.erase(new_buffer_id);
        }
    };
    SCOPE_EXIT {
        if (!settled) {
            rollback();
        }
    };

    const uint32_t size = static_cast<uint32_t>(overlap.end - overlap.begin);
    new_buffer_id = slot_buffers.insert(runtime, overlap.begin, size);
    Buffer& new_buffer = slot_buffers[new_buffer_id];
    const size_t size_bytes = new_buffer.SizeBytes();

    for (const BufferId cut_id : overlap.cut) {
        DownloadBufferMemory(slot_buffers[cut_id]);
    }
    if (page_table_generation != expected_page_table_gen) [[unlikely]] {
        // The candidates no longer describe the page table: never publish from them.
        rollback();
        settled = true;
        return CreateBuffer(device_addr, wanted_size);
    }

    // No command uses these ranges yet. A clear ahead of the open pass leaves them unused, so
    // the uploads that follow do not have to end the pass either.
    const auto clear_new_range = [&](uint64_t offset, uint64_t range_size) {
        if (!runtime.ClearNewBuffer(new_buffer, static_cast<uint32_t>(offset), range_size)) {
            runtime.ClearBuffer(new_buffer, static_cast<uint32_t>(offset), range_size, 0);
            new_buffer.MarkUsage(offset, range_size);
        }
    };
    if (overlap.ids.empty()) {
        clear_new_range(0, size_bytes);
        MarkBufferContentChanged(new_buffer);
    } else {
        std::sort(overlap.ids.begin(), overlap.ids.end(),
                  [this](BufferId lhs, BufferId rhs) {
                      return slot_buffers[lhs].CpuAddr() < slot_buffers[rhs].CpuAddr();
                  });
        boost::container::small_vector<std::pair<DAddr, DAddr>, 16> covered;
        covered.reserve(overlap.ids.size());
        for (const BufferId overlap_id : overlap.ids) {
            const Buffer& overlap_buf = slot_buffers[overlap_id];
            covered.emplace_back(overlap_buf.CpuAddr(),
                                 overlap_buf.CpuAddr() + overlap_buf.SizeBytes());
        }
        const boost::container::small_vector<ByteRange, 16> gaps =
            ComputeOverlapUncoveredGaps(overlap.begin, size_bytes, covered);
        for (const ByteRange& gap : gaps) {
            clear_new_range(gap.offset, gap.size);
        }
        MarkBufferContentChanged(new_buffer);
        for (const BufferId overlap_id : overlap.ids) {
            JoinOverlap(new_buffer_id, overlap_id, !overlap.has_stream_leap);
        }
    }

    // Commit phase (no-throw): publish the new mapping in one shot and retain old allocations
    // through delayed_destruction_ring until their last GPU use completes.
    settled = true;
    for (const BufferId cut_id : overlap.cut) {
        DeleteBuffer(cut_id);
    }
    if (!overlap.ids.empty()) {
        RetireReplacedBuffers(overlap.ids);
    }
    frame_created_buffers.push_back(new_buffer_id);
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
    ++page_table_generation;
    const DAddr device_addr_begin = buffer.CpuAddr();
    const DAddr device_addr_end = device_addr_begin + size;
    const uint64_t page_begin = device_addr_begin / CACHING_PAGESIZE;
    const uint64_t page_end = Common::DivCeil(device_addr_end, CACHING_PAGESIZE);
    for (uint64_t page = page_begin; page != page_end; ++page) {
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
bool BufferCache<P>::SynchronizeBuffer(Buffer& buffer, DAddr device_addr, uint32_t size) {
    if (buffer.AllPagesClean()) [[likely]] {
        return true;
    }
    // Keep ordinary uploads local; only sparse assembly needs the caller-visible copy list.
    boost::container::small_vector<BufferCopy, 4> copies;
    return SynchronizeBuffer(buffer, device_addr, size, copies);
}

template <class P>
bool BufferCache<P>::SynchronizeBuffer(Buffer& buffer, DAddr device_addr, uint32_t size,
                                       boost::container::small_vector<BufferCopy, 4>& copies) {
    // Rejected guest ranges bind the null buffer. Never pass their original
    // addresses to the memory tracker, whose table has the same finite bounds.
    if (buffer.SizeBytes() == 0 || buffer.AllPagesClean()) [[likely]] {
        return true;
    }
    uint64_t total_size_bytes = 0;
    DAddr buffer_start = buffer.CpuAddr();
    const auto add_upload = [&](DAddr start, DAddr end) {
        if (start == end) {
            return;
        }
        const uint64_t range_size = end - start;
        copies.push_back(BufferCopy{
            .src_offset = total_size_bytes,
            .dst_offset = start - buffer_start,
            .size = range_size,
        });
        total_size_bytes += range_size;
    };
    memory_tracker.ForEachUploadRange(device_addr, size, [&](uint64_t device_addr_out, uint64_t range_size) {
        // What the GPU wrote is newer than guest memory until it is downloaded
        DAddr upload_start = device_addr_out;
        ForEachGpuModifiedInRange(device_addr_out, range_size,
                                  [&](DAddr gpu_start, DAddr gpu_end) {
                                      add_upload(upload_start, gpu_start);
                                      upload_start = gpu_end;
                                  });
        add_upload(upload_start, device_addr_out + range_size);
    });
    if (total_size_bytes == 0) {
        if (!buffer.CpuCleanChecked()) [[unlikely]] {
            if (!memory_tracker.HasCpuWork(buffer_start, buffer.SizeBytes())) {
                buffer.SetAllPagesClean();
            } else {
                buffer.SetCpuCleanChecked();
            }
        }
        return true;
    }
    const std::span<BufferCopy> copies_span(copies.data(), copies.size());
    UploadMemory(buffer, total_size_bytes, copies_span);
    for (const BufferCopy& copy : copies) {
        MarkBufferContentChanged(buffer, buffer_start + copy.dst_offset, copy.size);
    }
    buffer.ClearCpuCleanChecked();
    if (!memory_tracker.HasCpuWork(buffer_start, buffer.SizeBytes())) {
        buffer.SetAllPagesClean();
    } else {
        buffer.SetCpuCleanChecked();
    }
    return false;
}

template <class P>
void BufferCache<P>::UploadMemory(Buffer& buffer, uint64_t total_size_bytes,
                                  std::span<BufferCopy> copies) {
    if (runtime.HasReadbackReferences()) {
        for (const BufferCopy& copy : copies) {
            runtime.InvalidateReadbackReference(buffer, copy.dst_offset, copy.size);
        }
    }
    MappedUploadMemory(buffer, total_size_bytes, copies);
}

template <class P>
void BufferCache<P>::MappedUploadMemory(Buffer& buffer, uint64_t total_size_bytes,
                                        std::span<BufferCopy> copies) {
    // Unified memory: a buffer the GPU is not using can be written in place.
    if constexpr (requires(Runtime& r, const Buffer& b) {
                      { r.CanDirectUpload(b) } -> std::convertible_to<bool>;
                      { b.Mapped() } -> std::convertible_to<uint8_t*>;
                  }) {
        if (runtime.CanDirectUpload(buffer)) {
            bool in_bounds = true;
            const uint64_t buf_size = buffer.SizeBytes();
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
                uint8_t* const dst_base = buffer.Mapped();
                for (const BufferCopy& copy : copies) {
                    const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
                    device_memory.ReadBlockUnsafe(device_addr, dst_base + copy.dst_offset,
                                                  copy.size);
                }
                return;
            }
        }
    }
    // Staging buffers round up to a power of two, so a huge upload is sliced. Never flush between
    // slices: that would drop the index and vertex bindings already recorded for the draw.
    constexpr uint64_t SliceThreshold = 64ULL << 20;
    constexpr uint64_t SliceSize = 32ULL << 20;
    if (total_size_bytes <= SliceThreshold) {
        MappedUploadSlice(buffer, total_size_bytes, copies);
        return;
    }
    std::vector<BufferCopy> slice;
    uint64_t slice_bytes = 0;
    const auto flush_slice = [&]() {
        if (slice.empty()) {
            return;
        }
        MappedUploadSlice(buffer, slice_bytes, slice);
        slice.clear();
        slice_bytes = 0;
    };
    for (const BufferCopy& copy : copies) {
        for (uint64_t done = 0; done < copy.size;) {
            const uint64_t size = std::min<uint64_t>(copy.size - done, SliceSize - slice_bytes);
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

template <class P>
void BufferCache<P>::MappedUploadSlice(Buffer& buffer, uint64_t total_size_bytes,
                                       std::span<BufferCopy> copies) {
    Async_Buffer upload_staging = runtime.UploadStagingBuffer(total_size_bytes);
    const std::span<uint8_t> staging_pointer = upload_staging.mapped_span;
    gpu_written_results.clear();
    for (BufferCopy& copy : copies) {
        uint8_t* const src_pointer = staging_pointer.data() + copy.src_offset;
        const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
        device_memory.ReadBlockUnsafe(device_addr, src_pointer, copy.size);
        device_memory.GpuWrittenResults(device_addr, copy.size, gpu_written_results);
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
        RecordUpload(buffer, upload_staging, split_copies);
        return;
    }
    RecordUpload(buffer, upload_staging, copies);
}

template <class P>
void BufferCache<P>::RecordUpload(Buffer& buffer, Async_Buffer& staging,
                                  std::span<const BufferCopy> copies) {
    const bool can_reorder = runtime.CanReorderUpload(buffer, copies);
    runtime.CopyBuffer(buffer, staging.buffer, copies, true, can_reorder);
    if (can_reorder) {
        return;
    }
    // This upload runs in order. A later one over the same bytes must not move ahead of it.
    for (const BufferCopy& copy : copies) {
        buffer.MarkUsage(copy.dst_offset, copy.size);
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
    std::vector<std::pair<DAddr, uint64_t>> holes;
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
                                  std::span<const uint8_t> inlined_buffer) {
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
                                                std::span<const uint8_t> inlined_buffer) {
    if (CoherenceGranulesActive()) [[unlikely]] {
        coherence_manager.OnDeviceRange(device_memory, Coherence::Manager::RangeEvent::InlineWrite,
                                        dest_address, copy_size);
    }
    ClearDownload(dest_address, copy_size);
    SubtractGpuModifiedRange(dest_address, copy_size);

    BufferId buffer_id = FindBuffer(dest_address, static_cast<uint32_t>(copy_size));
    Buffer& buffer = slot_buffers[buffer_id];
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        const uint64_t map_gen = coherence_manager.MappingGeneration();
        Coherence::ScopedDependencyCommand dep_cmd(
            &deps, Coherence::CommandDescriptor{
                       .kind = Coherence::CommandClass::InlineUpload,
                       .tick = runtime.CurrentTick(),
                       .mapping_gen = map_gen,
                   });
        deps.AddDeviceAccess(
            device_memory, dest_address, copy_size, Coherence::AccessIntent::Write,
            Coherence::AccessStage::Transfer,
            Coherence::ResourceRef{.domain = Coherence::ResourceDomain::Buffer,
                                   .id = buffer.ResourceUid(),
                                   .version = buffer.WriteVersion() + 1,
                                   .mapping_gen = map_gen});
    }
    SynchronizeBuffer(buffer, dest_address, static_cast<uint32_t>(copy_size));

    Async_Buffer upload_staging = runtime.UploadStagingBuffer(copy_size);
    std::array copies{BufferCopy{
        .src_offset = upload_staging.offset,
        .dst_offset = buffer.Offset(dest_address),
        .size = copy_size,
    }};
    uint8_t* const src_pointer = upload_staging.mapped_span.data();
    std::memcpy(src_pointer, inlined_buffer.data(), copy_size);
    RecordUpload(buffer, upload_staging, copies);
    MarkBufferContentChanged(buffer, dest_address, copy_size);
    content_signal.Raise();
}

template <class P>
void BufferCache<P>::DownloadBufferMemory(Buffer& buffer) {
    DownloadBufferMemory(buffer, buffer.CpuAddr(), buffer.SizeBytes());
}

template <class P>
void BufferCache<P>::DownloadBufferMemory(Buffer& buffer, DAddr device_addr, uint64_t size) {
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
    // Clear the lock-free page filter only after guest RAM receives the readback: until then
    // other threads must keep taking the buffer cache mutex.
    SCOPE_EXIT {
        coherence_manager.SyncBufferGpuModifiedDevicePages(device_addr, size);
    };
    boost::container::small_vector<BufferCopy, 1> copies;
    uint64_t total_size_bytes = 0;
    memory_tracker.ForEachDownloadRangeAndClear(
        device_addr, size, [&](uint64_t device_addr_out, uint64_t range_size) {
            const DAddr buffer_addr = buffer.CpuAddr();
            const auto add_download = [&](DAddr start, DAddr end) {
                const uint64_t new_offset = start - buffer_addr;
                const uint64_t new_size = end - start;
                copies.push_back(BufferCopy{
                    .src_offset = new_offset,
                    .dst_offset = total_size_bytes,
                    .size = new_size,
                });
                // Align up to avoid cache conflicts
                constexpr uint64_t align = 64ULL;
                constexpr uint64_t mask = ~(align - 1ULL);
                total_size_bytes += (new_size + align - 1) & mask;
            };

            ForEachGpuModifiedInRange(device_addr_out, range_size, add_download);
            ClearDownload(device_addr_out, range_size);
            coherence_manager.SubtractBufferGpuModifiedRangeDeferred(device_addr_out, range_size);
        });
    if (total_size_bytes == 0) {
        return;
    }
    // The ranges above no longer count as GPU modified. If the readback fails before guest RAM
    // holds the data, the buffer is still its only copy: track it again.
    bool downloaded = false;
    SCOPE_EXIT {
        if (downloaded) {
            return;
        }
        for (const BufferCopy& copy : copies) {
            const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
            memory_tracker.MarkRegionAsGpuModified(copy_device_addr, copy.size);
            AddGpuModifiedRange(copy_device_addr, copy.size);
            AddUncommittedGpuModifiedRange(copy_device_addr, copy.size);
        }
    };

    const auto record_download = [&](DAddr addr, uint64_t bytes) {
        coherence_manager.Readbacks().Record(addr, bytes);
        if (CoherenceGranulesActive()) [[unlikely]] {
            coherence_manager.OnDeviceRange(device_memory, Coherence::Manager::RangeEvent::GuestDownload,
                                            addr, bytes);
        }
    };
    // Unified memory: the buffer can be read in place once its last GPU use completes.
    if constexpr (requires(Runtime& r, const Buffer& b) {
                      { r.CanDirectDownload(b) } -> std::convertible_to<bool>;
                      { b.Mapped() } -> std::convertible_to<uint8_t*>;
                      { b.LastUsageTick() } -> std::convertible_to<uint64_t>;
                      { b.LastGpuCopyTick() } -> std::convertible_to<uint64_t>;
                      r.WaitForTick(uint64_t{});
                  }) {
        if (runtime.CanDirectDownload(buffer)) {
            const uint64_t buf_size = buffer.SizeBytes();
            bool in_bounds = true;
            for (const BufferCopy& copy : copies) {
                if (copy.src_offset > buf_size || copy.size > buf_size - copy.src_offset) {
                    in_bounds = false;
                    break;
                }
            }
            if (in_bounds) {
                const uint64_t raw_tick =
                    std::max(buffer.LastUsageTick(), buffer.LastGpuCopyTick());
                if (raw_tick != 0) {
                    const uint64_t sync_tick = std::min(raw_tick + 1, runtime.CurrentTick());
                    runtime.WaitForTick(sync_tick);
                } else {
                    runtime.Finish();
                }
                const uint8_t* const src_base = buffer.Mapped();
                for (const BufferCopy& copy : copies) {
                    const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
                    device_memory.WriteBlockForGpuReadback(
                        copy_device_addr, src_base + copy.src_offset, copy.size);
                    record_download(copy_device_addr, copy.size);
                }
                downloaded = true;
                return;
            }
        }
    }
    // Staging buffers round up to a power of two: a larger readback would take 128 MiB or more.
    static constexpr uint64_t MAX_SINGLE_READBACK_BYTES = 64_MiB;
    if (total_size_bytes <= MAX_SINGLE_READBACK_BYTES) {
        Async_Buffer download_staging = runtime.DownloadStagingBuffer(total_size_bytes);
        const uint8_t* const mapped_memory = download_staging.mapped_span.data();
        for (BufferCopy& copy : copies) {
            copy.dst_offset += download_staging.offset;
            buffer.MarkUsage(copy.src_offset, copy.size);
        }
        runtime.CopyBuffer(download_staging.buffer, buffer, copies, true);
        runtime.Finish();
        for (const BufferCopy& copy : copies) {
            const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
            const uint64_t dst_offset = copy.dst_offset - download_staging.offset;
            device_memory.WriteBlockUnsafe(copy_device_addr, mapped_memory + dst_offset,
                                           copy.size);
            record_download(copy_device_addr, copy.size);
        }
    } else {
        static constexpr uint64_t SLICE_BYTES = 8_MiB;
        struct HostCopy {
            DAddr address;
            uint64_t offset;
            uint64_t size;
        };
        struct Slice {
            std::vector<BufferCopy> transfers;
            std::vector<HostCopy> host_copies;
            std::optional<Async_Buffer> staging;
            uint64_t used = 0;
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
                    record_download(copy.address, copy.size);
                }
                // Only after the host copy: the pool can reuse a freed slice.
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
            for (uint64_t copied = 0; copied < copy.size;) {
                Slice& slice = slices[submitted];
                const uint64_t aligned = Common::AlignUp(slice.used, 64ULL);
                if (aligned == SLICE_BYTES) {
                    submit_slice();
                    continue;
                }
                const uint64_t size = std::min(copy.size - copied, SLICE_BYTES - aligned);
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
    downloaded = true;
}

template <class P>
void BufferCache<P>::DeleteBuffer(BufferId buffer_id, bool do_not_mark) {
    ++buffer_deletions;
    bool dirty_index{false};
    boost::container::small_vector<uint64_t, NUM_VERTEX_BUFFERS> dirty_vertex_buffers;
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
        channel_state->index_source = {};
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

    for (uint32_t index = 0; index < channel_state->vertex_buffers.size(); index++) {
        Binding& binding = channel_state->vertex_buffers[index];
        if (binding.buffer_id == buffer_id) {
            binding.buffer_id = BufferId{};
            channel_state->active_vertex_buffers_mask &= ~(1U << index);
            channel_state->vertex_sources[index] = {};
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
    const uint64_t retired_bytes = slot_buffers[buffer_id].SizeBytes();
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        const ResourceLifetimeManager* const life = delayed_destruction_ring.Manager();
        const TimelinePoint retire_pt = life ? life->CaptureCurrentPoint()
                                             : TimelinePoint::Single(QueueId::Graphics, runtime.CurrentTick());
        const TimelinePoint completed_pt = life ? life->CaptureCompletedPoint() : TimelinePoint{};
        coherence_manager.Dependencies().RecordResourceRetire(
            Coherence::ResourceDomain::Buffer, slot_buffers[buffer_id].ResourceUid(),
            slot_buffers[buffer_id].WriteVersion(), retire_pt, completed_pt);
    }
    delayed_destruction_ring.Push(std::move(slot_buffers[buffer_id]), retired_bytes);
    slot_buffers.erase(buffer_id);

    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (dirty_index) {
        flags[Dirty::IndexBuffer] = true;
    }

    if (dirty_vertex_buffers.size() > 0) {
        flags[Dirty::VertexBuffers] = true;
        for (uint64_t index : dirty_vertex_buffers) {
            flags[Dirty::VertexBuffer0 + index] = true;
        }
    }
    channel_state->has_deleted_buffers = true;
    binding_signal.Raise();
}

template <class P>
void BufferCache<P>::RetireReplacedBuffers(std::span<const BufferId> replaced_ids) {
    ++buffer_deletions;
    bool dirty_index{false};
    boost::container::small_vector<uint64_t, NUM_VERTEX_BUFFERS> dirty_vertex_buffers;
    const auto is_replaced = [replaced_ids](BufferId id) {
        return id && std::ranges::find(replaced_ids, id) != replaced_ids.end();
    };
    const auto scalar_replace = [&is_replaced](Binding& binding) {
        if (is_replaced(binding.buffer_id)) {
            binding.buffer_id = BufferId{};
        }
    };
    const auto replace = [&scalar_replace](std::span<Binding> bindings) {
        std::ranges::for_each(bindings, scalar_replace);
    };

    if (is_replaced(channel_state->index_buffer.buffer_id)) {
        channel_state->index_buffer.buffer_id = BufferId{};
        channel_state->index_source = {};
        dirty_index = true;
    }
    for (SparseBuffer& sparse : sparse_buffers) {
        for (SparseBufferPart& part : sparse.parts) {
            if (is_replaced(part.buffer_id)) {
                part.buffer_id = BufferId{};
            }
        }
    }
    for (uint32_t index = 0; index < channel_state->vertex_buffers.size(); ++index) {
        Binding& binding = channel_state->vertex_buffers[index];
        if (is_replaced(binding.buffer_id)) {
            binding.buffer_id = BufferId{};
            channel_state->active_vertex_buffers_mask &= ~(1U << index);
            channel_state->vertex_sources[index] = {};
            dirty_vertex_buffers.push_back(index);
        }
    }
    std::ranges::for_each(channel_state->uniform_buffers, replace);
    std::ranges::for_each(channel_state->storage_buffers, replace);
    replace(channel_state->transform_feedback_buffers);
    replace(channel_state->compute_uniform_buffers);
    replace(channel_state->compute_storage_buffers);

    const bool deps_enabled = coherence_manager.DependenciesEnabled();
    for (const BufferId buffer_id : replaced_ids) {
        Buffer& buffer = slot_buffers[buffer_id];
        const size_t size = buffer.SizeBytes();
        total_used_memory -= Common::AlignUp(size, 1024);
        lru_cache.Free(buffer.getLRUID());
        if (deps_enabled) [[unlikely]] {
            const ResourceLifetimeManager* const life = delayed_destruction_ring.Manager();
            const TimelinePoint retire_pt =
                life ? life->CaptureCurrentPoint()
                     : TimelinePoint::Single(QueueId::Graphics, runtime.CurrentTick());
            const TimelinePoint completed_pt = life ? life->CaptureCompletedPoint() : TimelinePoint{};
            coherence_manager.Dependencies().RecordResourceRetire(
                Coherence::ResourceDomain::Buffer, buffer.ResourceUid(), buffer.WriteVersion(),
                retire_pt, completed_pt);
        }
        delayed_destruction_ring.Push(std::move(buffer), size);
        slot_buffers.erase(buffer_id);
    }

    Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
    if (dirty_index) {
        flags[Dirty::IndexBuffer] = true;
    }
    if (!dirty_vertex_buffers.empty()) {
        flags[Dirty::VertexBuffers] = true;
        for (const uint64_t index : dirty_vertex_buffers) {
            flags[Dirty::VertexBuffer0 + index] = true;
        }
    }
    channel_state->has_deleted_buffers = true;
    binding_signal.Raise();
}

template <class P>
Binding BufferCache<P>::NativeStorageBufferBinding(GPUVAddr ssbo_addr, uint32_t indirect_offset,
                                                   bool is_written, bool may_have_size) const {
    static constexpr uint32_t DEFAULT_SIZE = static_cast<uint32_t>(8_MiB);
    // A pointer read from a table is the base of a pool of objects, read far past it: Ocarina of
    // Time's light probes lie about 130 MiB past theirs.
    static constexpr uint32_t TABLE_SIZE = static_cast<uint32_t>(256_MiB);
    const bool is_table = indirect_offset != NO_INDIRECT_OFFSET;
    if (is_table) {
        const GPUVAddr table = gpu_memory->Read<uint64_t>(ssbo_addr);
        if (table == 0) {
            return NULL_BINDING;
        }
        ssbo_addr = table + indirect_offset;
    }
    const GPUVAddr gpu_addr = gpu_memory->Read<uint64_t>(ssbo_addr);
    if (gpu_addr == 0 || !gpu_memory->IsWithinGPUAddressRange(gpu_addr)) {
        return NULL_BINDING;
    }
    uint32_t size = is_table && !is_written ? TABLE_SIZE : DEFAULT_SIZE;
    if (may_have_size && !is_table) {
        // The next word is usually another parameter, but a larger size there is used
        const uint64_t next = gpu_memory->Read<uint64_t>(ssbo_addr + sizeof(uint64_t));
        if (next > DEFAULT_SIZE && next <= TABLE_SIZE) {
            size = static_cast<uint32_t>(next);
        }
    }
    const GPUVAddr aligned_gpu_addr = Common::AlignDown(gpu_addr, runtime.GetStorageBufferAlignment());

    // Looking the mapping up walks its pages
    struct CachedSize {
        size_t owner;
        uint64_t generation;
        GPUVAddr gpu_addr;
        uint32_t wanted;
        uint32_t size;
    };
    thread_local std::array<CachedSize, 4096> cached_sizes{};
    const size_t owner = gpu_memory->GetID() + 1;
    const uint64_t generation = gpu_memory->MappingGeneration();
    CachedSize& cached = cached_sizes[((aligned_gpu_addr ^ size) * 0x9E3779B97F4A7C15ULL) >> 52];
    // The size depends on the pages it covers and, if shorter than wanted, on the page that
    // ended it: a mapping change elsewhere leaves it alone
    const auto unchanged = [&] {
        const size_t span = std::min<size_t>(size, size_t{cached.size} + 1);
        if (!gpu_memory->MappingUnchangedSince(cached.generation, aligned_gpu_addr, span)) {
            return false;
        }
        cached.generation = generation;
        return true;
    };
    if (cached.owner != owner || cached.gpu_addr != aligned_gpu_addr || cached.wanted != size ||
        (cached.generation != generation && !unchanged())) {
        cached = {
            .owner = owner,
            .generation = generation,
            .gpu_addr = aligned_gpu_addr,
            .wanted = size,
            .size = static_cast<uint32_t>(gpu_memory->MaxContinuousRange(
                aligned_gpu_addr,
                std::min<size_t>(gpu_memory->GetMemoryLayoutSize(aligned_gpu_addr), size))),
        };
        if (!gpu_memory->MappingStableAt(generation)) {
            // Read during a change, which the log may not show as later than the generation
            cached.owner = 0;
        }
    }
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(aligned_gpu_addr);
    if (!device_addr || cached.size == 0) {
        return NULL_BINDING;
    }
    return Binding{
        .device_addr = *device_addr,
        .size = cached.size,
        .buffer_id = BufferId{},
    };
}

template <class P>
Binding BufferCache<P>::StorageBufferBinding(GPUVAddr ssbo_addr, uint32_t cbuf_index,
                                             uint32_t cbuf_offset, bool is_written) const {
    const GPUVAddr gpu_addr = gpu_memory->Read<uint64_t>(ssbo_addr);
    // The NVN driver buffer (index 0) is known to pack the SSBO address followed by its size,
    // in the range the shader recompiler biases towards. Elsewhere in that buffer the next word
    // is unrelated data: a game kept a 1 there, and its compute shader then wrote past the bound
    // range, over the buffers placed after it.
    static constexpr uint32_t NVN_SSBO_BEGIN = 0x110;
    static constexpr uint32_t NVN_SSBO_END = 0x610;
    const bool is_nvn_descriptor =
        cbuf_index == 0 && cbuf_offset >= NVN_SSBO_BEGIN && cbuf_offset < NVN_SSBO_END;
    const uint32_t declared_size = is_nvn_descriptor ? gpu_memory->Read<uint32_t>(ssbo_addr + 8) : 0;
    const auto requested_size = [&]() {
        if (declared_size != 0) {
            return declared_size;
        }
        // Other titles (notably Doom Eternal) may use STG/LDG on buffer addresses in custom defined
        // cbufs, which do not store the sizes adjacent to the addresses, so use the fully
        // mapped buffer size for now.
        const uint32_t memory_layout_size = static_cast<uint32_t>(gpu_memory->GetMemoryLayoutSize(gpu_addr));
        return std::min(memory_layout_size, static_cast<uint32_t>(8_MiB));
    }();
    // A physical discontinuity is not necessarily the end of the guest buffer. Keep the
    // contiguous prefix for the linear path, then assemble later mapped pages below.
    const uint32_t size = static_cast<uint32_t>(gpu_memory->MaxContinuousRange(gpu_addr, requested_size));
    // Alignment only applies to the offset of the buffer
    const uint32_t alignment = runtime.GetStorageBufferAlignment();
    const GPUVAddr aligned_gpu_addr = Common::AlignDown(gpu_addr, alignment);
    const uint32_t aligned_size = static_cast<uint32_t>(gpu_addr - aligned_gpu_addr) + size;

    const std::optional<DAddr> aligned_device_addr = gpu_memory->GpuToCpuAddress(aligned_gpu_addr);
    if (requested_size != 0 && size != requested_size) {
        // A sparse allocation can start with an unmapped page. Its later pages still have to
        // be accessible from the descriptor's original base; the assembled buffer supplies
        // zeros for holes. Resolve this before rejecting an unmapped linear buffer.
        if (const std::optional<std::pair<GPUVAddr, std::size_t>> region = gpu_memory->GetSparseRegion(aligned_gpu_addr)) {
            const uint64_t region_size = region->first + region->second - aligned_gpu_addr;
            const uint64_t wanted_size = (gpu_addr - aligned_gpu_addr) + uint64_t{requested_size};
            const uint32_t sparse_size = static_cast<uint32_t>(std::min(region_size, wanted_size));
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
        const uint64_t wanted_size = (gpu_addr - aligned_gpu_addr) + uint64_t{requested_size};
        if (aligned_device_addr && wanted_size <= std::numeric_limits<uint32_t>::max()) {
            const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> ranges = gpu_memory->GetSubmappedRange(aligned_gpu_addr, wanted_size);
            uint64_t mapped_size = 0;
            for (const auto& [part_addr, part_size] : ranges) {
                if (part_addr != aligned_gpu_addr + mapped_size) {
                    break;
                }
                mapped_size += part_size;
            }
            if (mapped_size > aligned_size) {
                return Binding{
                    .device_addr = *aligned_device_addr,
                    .size = static_cast<uint32_t>(mapped_size),
                    .buffer_id = BufferId{},
                    .sparse_gpu_addr = aligned_gpu_addr,
                    .is_sparse = true,
                };
            }
        }
    }
    if (!aligned_device_addr || size == 0) {
        if (gpu_addr == 0 && requested_size == 0) {
            const uint64_t occurrence = empty_storage_warnings.Observe(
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
        .size = is_written ? aligned_size : static_cast<uint32_t>(cpu_end - *aligned_device_addr),
        .buffer_id = BufferId{},
    };
}

template <class P>
typename BufferCache<P>::SparseBuffer& BufferCache<P>::FindSparseBuffer(GPUVAddr gpu_addr,
                                                                       uint32_t size) {
    const typename std::vector<SparseBuffer>::iterator it = std::ranges::find_if(sparse_buffers, [&](const SparseBuffer& sparse) {
        return sparse.gpu_memory == gpu_memory && sparse.gpu_addr <= gpu_addr &&
               gpu_addr + size <= sparse.gpu_addr + sparse.size;
    });
    if (it != sparse_buffers.end()) {
        return *it;
    }
    // Cover the whole sparse allocation, its ranges are bound with many sizes
    GPUVAddr begin = gpu_addr;
    uint64_t total_size = size;
    if (const std::optional<std::pair<GPUVAddr, std::size_t>> region = gpu_memory->GetSparseRegion(gpu_addr)) {
        const GPUVAddr region_end = region->first + region->second;
        if (gpu_addr + size <= region_end && region->second <= std::numeric_limits<uint32_t>::max()) {
            begin = region->first;
            total_size = region->second;
        }
    }
    return sparse_buffers.emplace_back(SparseBuffer{
        .gpu_memory = gpu_memory,
        .gpu_addr = begin,
        .size = static_cast<uint32_t>(total_size),
        .capacity = 0,
        .buffer_id = {},
        .mapping_generation = ~uint64_t{},
        .frame_tick = frame_tick,
        .parts = {},
    });
}

template <class P>
void BufferCache<P>::ResizeSparseBuffer(SparseBuffer& sparse, uint32_t capacity) {
    if (sparse.buffer_id) {
        const uint64_t retired_bytes = slot_buffers[sparse.buffer_id].SizeBytes();
        delayed_destruction_ring.Push(std::move(slot_buffers[sparse.buffer_id]), retired_bytes);
        slot_buffers.erase(sparse.buffer_id);
        // Published bindings may name the retired buffer
        binding_signal.Raise();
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
void BufferCache<P>::UpdateSparseBuffer(GPUVAddr gpu_addr, uint32_t size) {
    // Host memory is committed in steps as the guest maps more of the range
    static constexpr uint64_t CAPACITY_STEP = 16_MiB;

    SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    sparse.frame_tick = frame_tick;
    sparse.bind_tick = sparse_bind_tick;
    has_bound_sparse = true;

    const uint64_t mapping_generation = gpu_memory->MappingGeneration();
    if (sparse.mapping_generation != mapping_generation) {
        sparse.mapping_generation = mapping_generation;
        const boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> ranges = gpu_memory->GetSubmappedRange(sparse.gpu_addr, sparse.size);
        std::vector<SparseBufferPart> parts;
        parts.reserve(ranges.size());
        uint64_t extent = 0;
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
                .size = static_cast<uint32_t>(part_size),
                .offset = static_cast<uint32_t>(part_addr - sparse.gpu_addr),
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
            extent = std::max(extent, uint64_t{part.offset} + part.size);
            parts.push_back(part);
        }
        while (old != sparse.parts.end()) {
            clear_old_part(*old++);
        }
        sparse.parts = std::move(parts);

        const uint64_t capacity = std::min<uint64_t>(
            sparse.size, Common::AlignUp(std::max<uint64_t>(extent, 1), CAPACITY_STEP));
        if (capacity > sparse.capacity) {
            ResizeSparseBuffer(sparse, static_cast<uint32_t>(capacity));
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
                                                                       uint32_t size) {
    const SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    const uint32_t offset = static_cast<uint32_t>(gpu_addr - sparse.gpu_addr);
    ASSERT(offset < sparse.capacity);
    return SparseBinding{
        .buffer_id = sparse.buffer_id,
        .offset = offset,
        .size = std::min(size, sparse.capacity - offset),
    };
}

template <class P>
typename BufferCache<P>::SparseBinding BufferCache<P>::SynchronizeSparseBuffer(GPUVAddr gpu_addr,
                                                                              uint32_t size) {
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

        const uint64_t source_offset = source.Offset(part.device_addr);
        copies.clear();
        if (is_stale) {
            copies.push_back(BufferCopy{
                .src_offset = source_offset,
                .dst_offset = part.offset,
                .size = part.size,
            });
        } else {
            for (const BufferCopy& upload : uploads) {
                const uint64_t begin = std::max<uint64_t>(upload.dst_offset, source_offset);
                const uint64_t end =
                    std::min<uint64_t>(upload.dst_offset + upload.size, source_offset + part.size);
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
void BufferCache<P>::MarkSparseWrite(GPUVAddr gpu_addr, uint32_t size) {
    // Several writable descriptors can bind the same region of one assembled buffer.
    if (std::ranges::find(sparse_writes, std::pair{gpu_addr, size}) != sparse_writes.end()) {
        return;
    }
    sparse_writes.emplace_back(gpu_addr, size);
    const SparseBuffer& sparse = FindSparseBuffer(gpu_addr, size);
    runtime.MarkHostWrite(slot_buffers[sparse.buffer_id]);
    const uint64_t begin = gpu_addr - sparse.gpu_addr;
    const uint64_t end = begin + size;
    for (const SparseBufferPart& part : sparse.parts) {
        const uint64_t write_begin = std::max<uint64_t>(part.offset, begin);
        const uint64_t write_end = std::min<uint64_t>(uint64_t{part.offset} + part.size, end);
        if (write_begin >= write_end) {
            continue;
        }
        // The canonical buffer receives the bytes after the draw or dispatch is recorded.
        const DAddr device_addr = part.device_addr + (write_begin - part.offset);
        const uint64_t write_size = write_end - write_begin;
        device_memory.InvalidateNativeReadRegion(device_addr, write_size);
        MarkRegionAsGpuModified(device_addr, write_size);
        AddGpuModifiedRange(device_addr, write_size);
        AddUncommittedGpuModifiedRange(device_addr, write_size);
        AddUntrackedGpuWrite(device_addr, write_size);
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
        const uint64_t begin = gpu_addr - sparse.gpu_addr;
        const uint64_t end = write_end - sparse.gpu_addr;
        for (const SparseBufferPart& part : sparse.parts) {
            const uint64_t copy_begin = std::max<uint64_t>(part.offset, begin);
            const uint64_t copy_end = std::min<uint64_t>(uint64_t{part.offset} + part.size, end);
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
            if (part.offset < end && begin < uint64_t{part.offset} + part.size) {
                part.content_version = slot_buffers[part.buffer_id].content_version;
            }
        }
    }
    sparse_writes.clear();
}

template <class P>
void BufferCache<P>::RemoveUnusedSparseBuffers() {
    static constexpr uint64_t TICKS_TO_REMOVE = 600;

    std::erase_if(sparse_buffers, [this](SparseBuffer& sparse) {
        if (sparse.frame_tick + TICKS_TO_REMOVE > frame_tick) {
            return false;
        }
        if (sparse.buffer_id) {
            const uint64_t retired_bytes = slot_buffers[sparse.buffer_id].SizeBytes();
        delayed_destruction_ring.Push(std::move(slot_buffers[sparse.buffer_id]), retired_bytes);
            slot_buffers.erase(sparse.buffer_id);
            binding_signal.Raise();
        }
        return true;
    });
}

template <class P>
TextureBufferBinding BufferCache<P>::GetTextureBufferBinding(GPUVAddr gpu_addr, uint32_t size,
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
std::pair<typename BufferCache<P>::Buffer*, uint32_t> BufferCache<P>::GetDrawIndirectCount() {
    Buffer& buffer = slot_buffers[channel_state->count_buffer_binding.buffer_id];
    return std::make_pair(&buffer, buffer.Offset(channel_state->count_buffer_binding.device_addr));
}

template <class P>
std::pair<typename BufferCache<P>::Buffer*, uint32_t> BufferCache<P>::GetDrawIndirectBuffer() {
    Buffer& buffer = slot_buffers[channel_state->indirect_buffer_binding.buffer_id];
    return std::make_pair(&buffer,
                          buffer.Offset(channel_state->indirect_buffer_binding.device_addr));
}
} // namespace VideoCommon
