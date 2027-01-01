// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <set>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/range_mutex.h"
#include "common/scratch_buffer.h"
#include "common/state_archive.h"
#include "common/virtual_buffer.h"
#include "yuzu_video_core/flush_region_cache_filter.h"
#include "yuzu_video_core/lock_order.h"

#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/operating_system.h>

namespace VideoCommon::Coherence {
class Manager;
}

namespace Core {

struct Asid {
    uint64_t id;
};

constexpr size_t DEVICE_PAGEBITS = 12ULL;
constexpr size_t DEVICE_PAGESIZE = 1ULL << DEVICE_PAGEBITS;
constexpr size_t DEVICE_PAGEMASK = DEVICE_PAGESIZE - 1ULL;

class DeviceMemory;

template <typename DTraits>
struct DeviceMemoryManagerAllocator;

template <typename Traits>
class DeviceMemoryManager {
    using DeviceInterface = typename Traits::DeviceInterface;
    using DeviceMethods = typename Traits::DeviceMethods;

public:
    DeviceMemoryManager(const IDeviceMemory & device_memory);
    ~DeviceMemoryManager();

    void BindInterface(DeviceInterface* device_inter);

    DAddr Allocate(size_t size);
    void AllocateFixed(DAddr start, size_t size);
    void Free(DAddr start, size_t size);

    void Map(DAddr address, uint64_t virtual_address, size_t size, Asid asid, bool track = false);

    void Unmap(DAddr address, size_t size);

    // Kept for the Host1x interface. Map derives continuity from the physical pages
    // it installs, including heap mappings that do not request pretracking.
    void TrackContinuity(DAddr, uint64_t, size_t, Asid) {}

    [[nodiscard]] uint64_t GuestAddress(DAddr address) const {
        if (address >= device_as_size) {
            return 0;
        }
        const std::atomic_ref<uint64_t> backing{
            const_cast<uint64_t&>(cpu_backing_address[address >> DEVICE_PAGEBITS])};
        const uint64_t page = backing.load(std::memory_order_relaxed) & guest_mask;
        return page == 0 ? 0 : page + (address & DEVICE_PAGEMASK);
    }

    // Write / Read
    template <typename T>
    T* GetPointer(DAddr address);

    template <typename T>
    const T* GetPointer(DAddr address) const;

    template <typename Func>
    void ApplyOpOnPAddr(uint64_t address, Common::ScratchBuffer<uint32_t>& buffer, Func&& operation) {
        DAddr subbits = static_cast<DAddr>(address & page_mask);
        const uint32_t base = compressed_device_addr[(address >> page_bits)];
        if ((base >> MULTI_FLAG_BITS) == 0) [[likely]] {
            const DAddr d_address = (static_cast<DAddr>(base) << page_bits) + subbits;
            operation(d_address);
            return;
        }
        InnerGatherDeviceAddresses(buffer, address);
        for (uint32_t value : buffer) {
            operation((static_cast<DAddr>(value) << page_bits) + subbits);
        }
    }

    template <typename Func>
    void ApplyOpOnPointer(const uint8_t* p, Common::ScratchBuffer<uint32_t>& buffer, Func&& operation) {
        uint64_t address = GetRawPhysicalAddr<uint8_t>(p);
        ApplyOpOnPAddr(address, buffer, operation);
    }

    // Returns true iff host pointer `p` maps to a single device address equal to `expected_daddr`
    // (no second aliased device mapping on the same guest page).
    [[nodiscard]] bool HasSingleDeviceMapping(const uint8_t* p, DAddr expected_daddr) const {
        const uint64_t address = GetRawPhysicalAddr<uint8_t>(p);
        const DAddr subbits = static_cast<DAddr>(address & page_mask);
        const uint32_t base = compressed_device_addr[(address >> page_bits)];
        if ((base >> MULTI_FLAG_BITS) != 0) {
            return false;
        }
        return ((static_cast<DAddr>(base) << page_bits) + subbits) == expected_daddr;
    }

    // A validated writeback pointer names the bytes actually stored, even
    // when an unrelated device mapping changes during the fence callback.
    [[nodiscard]] uint64_t PublishedPhysicalAddress(const uint8_t* ptr) const noexcept {
        return ptr ? GetRawPhysicalAddr(ptr) : 0;
    }

    // Dependency translation may run under a cache lock. Never wait here for
    // a remapper which could itself be waiting for that cache.
    [[nodiscard]] std::unique_lock<std::mutex> TryLockDependencyMapping() const {
        return std::unique_lock<std::mutex>{mapping_guard, std::try_to_lock};
    }

    // Only read while holding mapping_guard. The coherence generation can
    // advance *before* Map/Unmap reaches the actual page-table mutation.
    [[nodiscard]] uint64_t DependencyMappingRevision() const {
        return dependency_mapping_revision;
    }

    uint64_t GetPhysicalRawAddressFromDAddr(DAddr address) const {
        uint64_t subbits = static_cast<uint64_t>(address & page_mask);
        uint32_t paddr = compressed_physical_ptr[(address >> page_bits)];
        if (paddr == 0) {
            return 0;
        }
        return (static_cast<uint64_t>(paddr - 1) << page_bits) + subbits;
    }

    template <typename T>
    void Write(DAddr address, T value);

    template <typename T>
    T Read(DAddr address) const;

    uint8_t* GetSpan(const DAddr src_addr, const std::size_t size);
    const uint8_t* GetSpan(const DAddr src_addr, const std::size_t size) const;

    void ReadBlock(DAddr address, void* dest_pointer, size_t size);
    void ReadBlockUnsafe(DAddr address, void* dest_pointer, size_t size);
    void WriteBlock(DAddr address, const void* src_pointer, size_t size);
    void WriteBlockUnsafe(DAddr address, const void* src_pointer, size_t size);
    void WriteBlockForGpuReadback(DAddr address, const void* src_pointer, size_t size);
    bool TryRunInPlaceGpuReadback(DAddr address, size_t size,
                                  void (*fn)(uint8_t*, uint64_t, void*), void* user);

    Asid RegisterProcess(IMemory * memory);
    void UnregisterProcess(Asid id);

    void UpdatePagesCachedCount(DAddr addr, size_t size, int32_t delta);

    /// Lock-free: true when every page of the region is cached exactly once
    [[nodiscard]] bool IsCachedOnce(DAddr addr, size_t size) const {
        const size_t page_end = (addr + size + page_size - 1) >> page_bits;
        for (size_t page = addr >> page_bits; page < page_end; ++page) {
            if (cached_pages->at(page >> subentries_shift).Count(page).load(
                    std::memory_order_acquire) != 1) {
                return false;
            }
        }
        return true;
    }
    /// Serialized with device mapping changes: a hold is never released, or taken, while
    /// DetachReadCachedHolds moves the holds of a remapped page to its debt
    void UpdatePagesReadCachedCount(DAddr addr, size_t size, int32_t delta) {
        std::scoped_lock apply_lk{release_apply_mutex};
        UpdatePagesReadCachedCountLocked(addr, size, delta);
    }
    /// Lock-free: true when one cache alone keeps every page of the region read-cached
    [[nodiscard]] bool IsReadCachedOnce(DAddr addr, size_t size) const {
        const size_t page_end = (addr + size + page_size - 1) >> page_bits;
        for (size_t page = addr >> page_bits; page < page_end; ++page) {
            if (read_cached_pages->at(page >> subentries_shift).Count(page).load(
                    std::memory_order_acquire) != 1) {
                return false;
            }
        }
        return true;
    }
    /// Lock-free: true when any page of the region is read-cached by at least one cache
    [[nodiscard]] bool IsRegionReadCached(DAddr addr, size_t size) const {
        const size_t page_end = (addr + size + page_size - 1) >> page_bits;
        for (size_t page = addr >> page_bits; page < page_end; ++page) {
            if (read_cached_pages->at(page >> subentries_shift).Count(page).load(
                    std::memory_order_acquire) != 0) {
                return true;
            }
        }
        return false;
    }
    void UpdatePagesWriteProtectedCount(DAddr addr, uint64_t size, int32_t delta);
    // Pages holding bytes the GPU wrote stay cached and write protected, even once a CPU write
    // untracked them: every later CPU write there is reported exactly, never as a coarse write.
    void UpdatePagesGpuModifiedCount(DAddr addr, uint64_t size, int32_t delta) {
        UpdatePagesCachedCount(addr, size, delta);
        UpdatePagesWriteProtectedCount(addr, size, delta);
    }
    // Count releases queued under a cache mutex and applied once it is released: the page
    // protection calls then don't block the threads waiting for that mutex. A page staying
    // protected a little longer is what another cache holding it does already. A mapping
    // change applies the queue first, so a release always reaches the page it was queued for.
    void QueueGpuModifiedRelease(DAddr addr, uint64_t size) {
        QueueRelease(addr, size, true);
    }
    void QueueReadCachedRelease(DAddr addr, uint64_t size) {
        QueueRelease(addr, size, false);
    }
    void ApplyQueuedReleases() {
        if (!has_queued_releases.load(std::memory_order_acquire)) {
            return;
        }
        // Held while applying: a mapping change waits until the releases reached their pages
        std::scoped_lock apply_lk{release_apply_mutex};
        ApplyReleaseBatch();
    }
    // Held by a mapping change: waits for a batch another thread is applying, even when the
    // queue looks empty, applies what is queued, and keeps other batches out until the new
    // backing is in place. Producers only take the queue mutex: they never wait on it.
    [[nodiscard]] std::unique_lock<Common::NamedMutex> LockReleasesForMappingChange() {
        std::unique_lock apply_lk{release_apply_mutex};
        ApplyReleaseBatch();
        return apply_lk;
    }
    // Append the ranges of pending query results the GPU already copied into its buffers.
    void GpuWrittenResults(DAddr address, size_t size, std::vector<std::pair<DAddr, uint64_t>>& ranges);
    // Whether read-cached pages fault on CPU access in every registered process.
    bool ProtectsReadCachedPages();
    bool ProtectsQueryResults();
    // Called on the serialized GPU producer, under its execution lock.
    void RegisterNativeRead(DAddr addr, size_t size);
    void InvalidateNativeReadRegion(DAddr addr, size_t size);

    // Presence remains conservative across deletion, remapping and address reuse.
    void RegisterFlushCacheRegion(DAddr addr, uint64_t size, VideoCommon::CacheType types) {
        flush_cache_filter.Register(addr, size, types);
    }

    [[nodiscard]] VideoCommon::CacheType FilterFlushCaches(
        DAddr addr, uint64_t size, VideoCommon::CacheType requested) const {
        return flush_cache_filter.Filter(addr, size, requested);
    }

    void SetCoherenceManager(VideoCommon::Coherence::Manager* manager) noexcept {
        coherence_manager.store(manager, std::memory_order_release);
    }

    static constexpr size_t AS_BITS = Traits::device_virtual_bits;

    const uint8_t* PhysicalBase() const noexcept {
        return reinterpret_cast<const uint8_t*>(physical_base);
    }
    uint64_t PhysicalSize() const noexcept {
        return static_cast<uint64_t>(compressed_device_addr.size()) << page_bits;
    }
    static constexpr size_t PageBits() noexcept {
        return page_bits;
    }
    /// Whether a device page maps this physical page (the GPU can read it)
    bool IsPhysicalPageMapped(size_t physical_page) const noexcept {
        return compressed_device_addr[physical_page] != 0;
    }
    /// Calls func(device_address, size) for each run of device pages mapped to memory
    template <typename Func>
    void ForEachMappedDeviceRange(Func&& func) const {
        constexpr size_t pages = device_as_size >> page_bits;
        size_t start = 0;
        bool open = false;
        for (size_t page = 0; page <= pages; ++page) {
            const bool mapped = page < pages && compressed_physical_ptr[page] != 0;
            if (mapped && !open) {
                start = page;
                open = true;
            } else if (!mapped && open) {
                func(static_cast<DAddr>(start) << page_bits,
                     static_cast<uint64_t>(page - start) << page_bits);
                open = false;
            }
        }
    }
    /// Saves or loads the allocations and the mappings. The processes have to be registered, and their
    /// memory mapped, before loading.
    void Serialize(Common::StateArchive& ar);
    void MarkBackingPinned(uint64_t physical_offset, uint64_t length) const {
        backing_memory.MarkBackingPinned(physical_offset, length);
    }
    void UnmarkBackingPinned(uint64_t physical_offset, uint64_t length) const {
        backing_memory.UnmarkBackingPinned(physical_offset, length);
    }

    void EnableInPlaceReads() {
        if (InPlaceReadsEnabled()) {
            return;
        }
        excluded_pages.resize((device_as_size >> page_bits) / 64);
        in_place_ticks.resize_lazy(device_as_size >> page_bits);
        in_place_pages.resize((device_as_size >> page_bits) / 64);
        in_place_enabled.store(true, std::memory_order_release);
    }
    bool InPlaceReadsEnabled() const noexcept {
        return in_place_enabled.load(std::memory_order_acquire);
    }

    void ExcludeFromInPlace(DAddr addr, uint64_t size) noexcept {
        ForEachPage(addr, size, [this](uint64_t page) { SetPageBit(excluded_pages, page); });
    }
    bool IsExcludedFromInPlace(DAddr addr, uint64_t size) const noexcept {
        if (size != 0 && addr >= device_as_size) {
            return true;
        }
        bool written = false;
        ForEachPage(addr, size,
                    [&](uint64_t page) { written = written || TestPageBit(excluded_pages, page); });
        return written;
    }

    void MarkEngineWritten(DAddr addr, uint64_t size) noexcept {
        ForEachPage(addr, size, [this](uint64_t page) { SetPageBit(engine_pages, page); });
    }
    bool IsEngineWritten(DAddr addr, uint64_t size) const noexcept {
        if (size != 0 && addr >= device_as_size) {
            return true;
        }
        bool written = false;
        ForEachPage(addr, size,
                    [&](uint64_t page) { written = written || TestPageBit(engine_pages, page); });
        return written;
    }
    void PrepareEngineWrite(DAddr addr, uint64_t size);

    void HoldInPlaceRead(DAddr addr, uint64_t size, uint64_t tick) {
        ForEachPage(addr, size, [&](uint64_t page) {
            std::atomic_ref<uint64_t>{in_place_ticks[page]}.store(tick, std::memory_order_relaxed);
        });
        // Pairs with the fence in ReleaseInPlaceReads: a release either sees this tick, or this
        // sees the release and protects the page again after it
        std::atomic_thread_fence(std::memory_order_seq_cst);
        bool unprotected = in_place_releasing.load(std::memory_order_relaxed);
        ForEachPage(addr, size, [&](uint64_t page) {
            unprotected = unprotected || !TestPageBit(in_place_pages, page);
        });
        if (!unprotected) [[likely]] {
            return;
        }
        std::scoped_lock lock{in_place_mutex};
        ForEachPage(addr, size, [this](uint64_t page) {
            if (TestPageBit(in_place_pages, page)) {
                return;
            }
            SetPageBit(in_place_pages, page);
            TrapCpuWrites(page);
        });
    }

    template <typename Wait>
    void ReleaseInPlaceReads(DAddr addr, uint64_t size, Wait&& wait) {
        if (!InPlaceReadsEnabled()) {
            return;
        }
        ForEachPage(addr, size, [&](uint64_t page) {
            while (TestPageBit(in_place_pages, page)) {
                const uint64_t tick =
                    std::atomic_ref<uint64_t>{in_place_ticks[page]}.load(std::memory_order_acquire);
                wait(tick);
                std::scoped_lock lock{in_place_mutex};
                if (!TestPageBit(in_place_pages, page)) {
                    continue;
                }
                in_place_releasing.store(true, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                const uint64_t latest_tick =
                    std::atomic_ref<uint64_t>{in_place_ticks[page]}.load(std::memory_order_relaxed);
                if (latest_tick == tick) {
                    ClearPageBit(in_place_pages, page);
                    UntrapCpuWrites(page);
                    SetPageBit(excluded_pages, page);
                }
                in_place_releasing.store(false, std::memory_order_release);
            }
        });
    }

private:
    static constexpr size_t device_virtual_bits = Traits::device_virtual_bits;

    /// Calls func(memory, vaddr, size) for each run of the range backed by one process
    template <typename Func>
    void ForEachProcessRange(DAddr addr, uint64_t size, Func&& func);
    template <typename Func>
    void ForRangeAndAliases(DAddr addr, uint64_t size, Func&& func);
    void MarkEngineWrittenAliases(DAddr addr, uint64_t size);
    bool HasAliases(uint64_t page) const noexcept {
        const uint32_t physical = compressed_physical_ptr[page];
        return physical != 0 && (compressed_device_addr[physical - 1U] >> MULTI_FLAG_BITS) != 0;
    }
    bool NeedsNoInPlacePreparation(uint64_t page) const noexcept {
        return !InPlaceReadsEnabled() ||
               (TestPageBit(excluded_pages, page) && !TestPageBit(in_place_pages, page));
    }
    static constexpr size_t device_as_size = 1ULL << device_virtual_bits;
    static constexpr size_t page_bits = 12;
    static constexpr size_t page_size = 1ULL << page_bits;
    static constexpr size_t page_mask = page_size - 1ULL;
    static constexpr uint32_t MULTI_FLAG_BITS = 31;
    static constexpr uint32_t MULTI_FLAG = 1U << MULTI_FLAG_BITS;
    static constexpr uint32_t MULTI_MASK = ~MULTI_FLAG;

    template <typename T>
    T* GetPointerFromRaw(uint64_t addr) {
        return reinterpret_cast<T*>(physical_base + addr);
    }

    template <typename T>
    const T* GetPointerFromRaw(uint64_t addr) const {
        return reinterpret_cast<T*>(physical_base + addr);
    }

    template <typename T>
    uint64_t GetRawPhysicalAddr(const T* ptr) const {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr) - physical_base);
    }

    // A set bit marks a change of physical run (including mapped/unmapped edges).
    // Higher levels mark nonempty words below, so updates and searches are bounded
    // by the address-space depth rather than the length of an adjacent run.
    void SetContinuityBoundary(size_t page, bool boundary);
    void UpdateContinuityBoundary(size_t page);
    size_t NextContinuityBoundary(size_t first_page, size_t end_page) const;

    void WalkBlock(const DAddr addr, const std::size_t size, auto on_unmapped, auto on_memory,
                   auto increment);

    void InnerGatherDeviceAddresses(Common::ScratchBuffer<uint32_t>& buffer, uint64_t address);

    template <typename Func>
    static void ForEachPage(DAddr addr, uint64_t size, Func&& func) {
        if (size == 0 || addr >= device_as_size) {
            return;
        }
        const uint64_t last_page = std::min<uint64_t>(addr + size - 1, device_as_size - 1) >> page_bits;
        for (uint64_t page = addr >> page_bits; page <= last_page; ++page) {
            func(page);
        }
    }
    void TrapCpuWrites(uint64_t page) {
        UpdatePagesCachedCount(page << page_bits, page_size, 1);
        UpdatePagesWriteProtectedCount(page << page_bits, page_size, 1);
    }
    void UntrapCpuWrites(uint64_t page) {
        UpdatePagesWriteProtectedCount(page << page_bits, page_size, -1);
        UpdatePagesCachedCount(page << page_bits, page_size, -1);
    }
    static void SetPageBit(Common::VirtualBuffer<uint64_t>& bits, uint64_t page) noexcept {
        std::atomic_ref<uint64_t> word{bits[page >> 6]};
        const uint64_t bit = uint64_t{1} << (page & 63);
        if ((word.load(std::memory_order_relaxed) & bit) == 0) {
            word.fetch_or(bit, std::memory_order_release);
        }
    }
    static void ClearPageBit(Common::VirtualBuffer<uint64_t>& bits, uint64_t page) noexcept {
        std::atomic_ref<uint64_t>{bits[page >> 6]}.fetch_and(~(uint64_t{1} << (page & 63)),
                                                        std::memory_order_release);
    }
    static bool TestPageBit(const Common::VirtualBuffer<uint64_t>& bits, uint64_t page) noexcept {
        const std::atomic_ref<uint64_t> word{const_cast<uint64_t&>(bits[page >> 6])};
        return (word.load(std::memory_order_acquire) & (uint64_t{1} << (page & 63))) != 0;
    }

    std::unique_ptr<DeviceMemoryManagerAllocator<Traits>> impl;

    const IDeviceMemory& backing_memory;
    const uintptr_t physical_base;
    DeviceInterface* device_inter;
    Common::VirtualBuffer<uint32_t> compressed_physical_ptr;
    Common::VirtualBuffer<uint32_t> compressed_device_addr;
    static constexpr size_t continuity_levels = (device_virtual_bits - page_bits + 5) / 6;
    std::array<Common::VirtualBuffer<uint64_t>, continuity_levels> continuity_boundaries;
    Common::VirtualBuffer<uint64_t> excluded_pages;
    Common::VirtualBuffer<uint64_t> engine_pages{(device_as_size >> page_bits) / 64};
    Common::VirtualBuffer<uint64_t> in_place_ticks;
    Common::VirtualBuffer<uint64_t> in_place_pages;
    std::atomic<bool> in_place_enabled{};
    Common::NamedMutex in_place_mutex{"in-place pages"};
    std::atomic<bool> in_place_releasing{};

    // Process memory interfaces

    std::deque<size_t> id_pool;
    std::deque<IMemory*> registered_processes;
    std::mutex process_guard;
    IMemory* GetRegisteredProcess(Asid asid);

    /// Device pages next to each other that show a process memory without a hole
    struct MappedRun {
        DAddr address;
        uint64_t virtual_address;
        uint64_t size;
        size_t asid;

        void Serialize(Common::StateArchive& ar) {
            ar(address, virtual_address, size, asid);
        }
    };
    std::vector<MappedRun> MappedRuns();

    // Memory protection management

    static constexpr size_t guest_max_as_bits = 39;
    static constexpr size_t guest_as_size = 1ULL << guest_max_as_bits;
    static constexpr size_t guest_mask = guest_as_size - 1ULL;
    static constexpr size_t asid_start_bit = guest_max_as_bits;

    std::pair<Asid, uint64_t> ExtractCPUBacking(size_t page_index) {
        uint64_t content = cpu_backing_address[page_index];
        const uint64_t address = content & guest_mask;
        const Asid asid{static_cast<size_t>(content >> asid_start_bit)};
        return std::make_pair(asid, address);
    }

    void InsertCPUBacking(size_t page_index, uint64_t address, Asid asid) {
        SetCPUBacking(page_index, address | (asid.id << asid_start_bit));
    }

    // GuestAddress reads it without mapping_guard
    void SetCPUBacking(size_t page_index, uint64_t content) {
        std::atomic_ref<uint64_t>{cpu_backing_address[page_index]}.store(content,
                                                                         std::memory_order_relaxed);
    }

    Common::VirtualBuffer<uint64_t> cpu_backing_address;
    using CounterType = uint8_t;
    using CounterAtomicType = std::atomic_uint8_t;
    static constexpr size_t subentries = 8 / sizeof(CounterType);
    static constexpr size_t subentries_mask = subentries - 1;
    static constexpr size_t subentries_shift =
        std::countr_zero(sizeof(uint64_t)) - std::countr_zero(sizeof(CounterType));
    class CounterEntry final {
    public:
        CounterEntry() = default;

        CounterAtomicType& Count(std::size_t page) {
            return values[page & subentries_mask];
        }

        const CounterAtomicType& Count(std::size_t page) const {
            return values[page & subentries_mask];
        }

    private:
        std::array<CounterAtomicType, subentries> values{};
    };
    static_assert(sizeof(CounterEntry) == subentries * sizeof(CounterType),
                  "CounterEntry should be 8 bytes!");

    static constexpr size_t num_counter_entries =
        (1ULL << (device_virtual_bits - page_bits)) / subentries;
    using CachedPages = std::array<CounterEntry, num_counter_entries>;
    std::unique_ptr<CachedPages> cached_pages;
    std::unique_ptr<CachedPages> read_cached_pages;
    VideoCommon::FlushRegionCacheFilter<Traits::device_virtual_bits> flush_cache_filter;
    // Physical pages opened by a completed native readback. Only actual GPU image
    // writes consume these observers; cache-management commands leave them alone.
    std::set<size_t> native_read_pages;
    Common::NamedMutex native_read_pages_mutex{"native read pages"};
    std::atomic<bool> has_native_read_pages{false};
    Common::RangeMutex counter_guard;
    mutable Common::NamedMutex mapping_guard{"device mapping"};
    uint64_t dependency_mapping_revision = 1;

    struct QueuedRelease {
        DAddr addr;
        uint64_t size;
        bool gpu_modified;
    };
    void QueueRelease(DAddr addr, uint64_t size, bool gpu_modified) {
        if (size == 0) {
            return;
        }
        std::scoped_lock lk{release_queue_mutex};
        queued_releases.push_back({addr, size, gpu_modified});
        has_queued_releases.store(true, std::memory_order_release);
    }
    // Caller holds release_apply_mutex
    void ApplyReleaseBatch() {
        {
            std::scoped_lock queue_lk{release_queue_mutex};
            applying_releases.swap(queued_releases);
            has_queued_releases.store(false, std::memory_order_relaxed);
        }
        for (const QueuedRelease& release : applying_releases) {
            if (release.gpu_modified) {
                UpdatePagesGpuModifiedCount(release.addr, release.size, -1);
            } else {
                UpdatePagesReadCachedCountLocked(release.addr, release.size, -1);
            }
        }
        applying_releases.clear();
    }
    // Only guards the queue: it is taken under cache mutexes, never while applying
    Common::NamedMutex release_queue_mutex{"page release queue"};
    Common::NamedMutex release_apply_mutex{"page release"};
    std::vector<QueuedRelease> queued_releases;
    std::vector<QueuedRelease> applying_releases;
    std::atomic<bool> has_queued_releases{false};

    // Caller holds release_apply_mutex
    void UpdatePagesReadCachedCountLocked(DAddr addr, size_t size, int32_t delta);
    // A read-cached hold reaches its CPU pages through the backing of its device pages. A
    // mapping change releases the holds still in flight on the pages they hold, then swallows
    // their releases: those would reach whatever backs the device pages by then.
    void DetachReadCachedHolds(DAddr address, size_t size);
    // Returns false when no page of the range has a detached hold
    bool ReleaseDetachedHolds(DAddr addr, size_t size, int32_t delta);
    // The OS counts a Cached watch per backed cached device page: it moves with the backing, except
    // on macOS, where it would clear another alias's flag. Caller holds counter_guard over the range.
    void MoveCachedWatches(DAddr address, size_t size, bool caching);
    Common::NamedMutex detached_holds_mutex{"detached holds"};
    std::unordered_map<size_t, int32_t> detached_read_cached_holds;
    std::atomic<bool> has_detached_holds{false};
    std::atomic<VideoCommon::Coherence::Manager*> coherence_manager{nullptr};
};

} // namespace Core
