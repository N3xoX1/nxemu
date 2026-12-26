// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// G1.3: Unified GPU/CPU Memory Coherency Manager.
//
// Always-on device-space tracking:
//   - Wave R1: lock-free device write history, compute write history, and GPU-modified page bitmap
//   - Wave R2: buffer GPU-modified and pending-download byte ranges
//   - Wave R3: unified protected-download lanes (Buffer & Image)
//   - Wave R5: lock-free query result page bitmaps
//
// Optional physical-page verification (`ManagerMode::Verify`, enabled by `NXEMU_COHERENCE_OBSERVER`):
//   - 64-shard physical-page byte masks and SMMU alias tracking with 4 KiB lock-free bitmaps
//     lazily allocated only when verify mode is used.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/range_sets.h"
#include "yuzu_video_core/buffer_cache/gpu_modified_ranges.h"
#include "yuzu_video_core/coherence/guest_readbacks.h"
#include "yuzu_video_core/coherence/physical_dependencies.h"
#include "yuzu_video_core/gpu_write_history.h"

namespace VideoCommon::Coherence {

enum class ManagerMode : std::uint8_t {
    Off = 0,
    Verify = 1,
};

/// Piece of a physical page touched by a translated device range.
struct PhysPiece {
    std::uint64_t page = 0;  ///< physical address >> 12
    std::uint32_t begin = 0; ///< byte offset in [0, 4096)
    std::uint32_t end = 0;   ///< byte offset in (begin, 4096]
};

struct ManagerStats {
    std::uint64_t gpu_writes = 0;
    std::uint64_t guest_downloads = 0;
    std::uint64_t cpu_writes = 0;
    std::uint64_t cpu_writes_over_gpu = 0;
    std::uint64_t conservative_avoided = 0;
    std::uint64_t verify_missed = 0;
    std::uint64_t alias_invalidations = 0;
    std::uint64_t mapping_changes = 0;
    std::uint64_t active_gpu_pages = 0;
};

/// Open-addressed map with backward-shift deletion and slot reuse.
template <typename Value>
class FlatPageMap {
public:
    static constexpr std::uint64_t kEmptyKey = ~std::uint64_t{0};

    [[nodiscard]] Value* Find(std::uint64_t key) noexcept {
        if (m_size == 0) {
            return nullptr;
        }
        const std::size_t mask = m_index.size() - 1;
        std::size_t pos = Hash(key) & mask;
        while (true) {
            const IndexSlot& s = m_index[pos];
            if (s.key == key) {
                return &m_slots[s.slot];
            }
            if (s.key == kEmptyKey) {
                return nullptr;
            }
            pos = (pos + 1) & mask;
        }
    }

    [[nodiscard]] const Value* Find(std::uint64_t key) const noexcept {
        return const_cast<FlatPageMap*>(this)->Find(key);
    }

    /// Returns {pointer, inserted}. Reuses freed slots to avoid steady-state heap allocations.
    std::pair<Value*, bool> FindOrInsert(std::uint64_t key) {
        if (m_index.empty() || (m_size + 1) * 10 >= m_index.size() * 7) {
            Rehash(m_index.empty() ? 16 : m_index.size() * 2);
        }
        const std::size_t mask = m_index.size() - 1;
        std::size_t pos = Hash(key) & mask;
        while (true) {
            IndexSlot& s = m_index[pos];
            if (s.key == key) {
                return {&m_slots[s.slot], false};
            }
            if (s.key == kEmptyKey) {
                std::uint32_t slot = 0;
                if (!m_free_slots.empty()) {
                    slot = m_free_slots.back();
                    m_free_slots.pop_back();
                    m_slots[slot] = Value{};
                } else {
                    slot = static_cast<std::uint32_t>(m_slots.size());
                    m_slots.emplace_back();
                }
                s.key = key;
                s.slot = slot;
                ++m_size;
                return {&m_slots[slot], true};
            }
            pos = (pos + 1) & mask;
        }
    }

    bool Erase(std::uint64_t key) noexcept {
        if (m_size == 0) {
            return false;
        }
        const std::size_t mask = m_index.size() - 1;
        std::size_t pos = Hash(key) & mask;
        while (true) {
            if (m_index[pos].key == kEmptyKey) {
                return false;
            }
            if (m_index[pos].key == key) {
                m_free_slots.push_back(m_index[pos].slot);
                --m_size;
                // Backward-shift deletion: zero tombstones, constant probe length under churn.
                std::size_t hole = pos;
                std::size_t cur = (hole + 1) & mask;
                while (m_index[cur].key != kEmptyKey) {
                    const std::size_t ideal = Hash(m_index[cur].key) & mask;
                    const bool dist_cur_gte_hole =
                        ((cur - ideal) & mask) >= ((cur - hole) & mask);
                    if (dist_cur_gte_hole) {
                        m_index[hole] = m_index[cur];
                        hole = cur;
                    }
                    cur = (cur + 1) & mask;
                }
                m_index[hole].key = kEmptyKey;
                return true;
            }
            pos = (pos + 1) & mask;
        }
    }

    void Clear() noexcept {
        for (IndexSlot& s : m_index) {
            s.key = kEmptyKey;
        }
        m_slots.clear();
        m_free_slots.clear();
        m_size = 0;
    }

    [[nodiscard]] std::size_t Size() const noexcept {
        return m_size;
    }

private:
    struct IndexSlot {
        std::uint64_t key = kEmptyKey;
        std::uint32_t slot = 0;
    };

    static constexpr std::size_t Hash(std::uint64_t x) noexcept {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ull;
        x ^= x >> 27;
        return static_cast<std::size_t>(x);
    }

    void Rehash(std::size_t new_cap) {
        std::vector<IndexSlot> next(new_cap);
        const std::size_t mask = new_cap - 1;
        for (const IndexSlot& s : m_index) {
            if (s.key == kEmptyKey) {
                continue;
            }
            std::size_t pos = Hash(s.key) & mask;
            while (next[pos].key != kEmptyKey) {
                pos = (pos + 1) & mask;
            }
            next[pos] = s;
        }
        m_index.swap(next);
    }

    std::vector<IndexSlot> m_index;
    std::vector<Value> m_slots;
    std::vector<std::uint32_t> m_free_slots;
    std::size_t m_size = 0;
};

class Manager {
public:
    static constexpr std::uint64_t kPageBits = 12;
    static constexpr std::uint64_t kPageSize = std::uint64_t{1} << kPageBits;
    static constexpr std::size_t kShardCount = 64;
    // Exact 4 KiB per-page bitmaps for the first 4 GiB of physical RAM (128 KiB each).
    static constexpr std::uint64_t kTrackedPages = std::uint64_t{1} << (32 - kPageBits); // 1M pages
    static constexpr std::size_t kBitmapWords = static_cast<std::size_t>(kTrackedPages / 64);

    enum class RangeEvent : std::uint8_t {
        BufferGpuWrite,
        ImageGpuWrite,
        QueryReportWrite,
        GuestDownload,
        EngineWrite,
        InlineWrite,
        DiscardedGpuWrite,
        Unmap,
    };

    /// RAII guard distinguishing SMMU map/unmap cache invalidations from guest CPU overwrites
    /// so dropping one virtual view preserves physical GPU tracking held through another alias.
    class ScopedMappingInvalidation {
    public:
        ScopedMappingInvalidation() noexcept {
            ++MappingInvalidationDepth();
        }
        ~ScopedMappingInvalidation() {
            --MappingInvalidationDepth();
        }
        ScopedMappingInvalidation(const ScopedMappingInvalidation&) = delete;
        ScopedMappingInvalidation& operator=(const ScopedMappingInvalidation&) = delete;
    };

    [[nodiscard]] static bool IsMappingInvalidationActive() noexcept {
        return MappingInvalidationDepth() != 0;
    }

    explicit Manager(bool enable_verify_tracking = DefaultMode() == ManagerMode::Verify);
    ~Manager();

    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;

    [[nodiscard]] PhysicalDependencyTracker& Dependencies() {
        if (!m_dependencies) [[unlikely]] {
            m_dependencies = std::make_unique<PhysicalDependencyTracker>();
        }
        return *m_dependencies;
    }
    [[nodiscard]] bool DependenciesEnabled() const noexcept {
        return m_dependencies != nullptr && m_dependencies->Enabled();
    }
    [[nodiscard]] std::uint64_t MappingGeneration() const noexcept {
        return m_mapping_generation.load(std::memory_order_acquire);
    }

    /// Single shared entry point for CPU / engine / host device-range writes.
    /// Zero cost when verify tracking is disabled: `get_tick` is never evaluated unless enabled.
    /// Lot 3 light production epochs plug in here without duplicating hooks across backends.
    template <typename DeviceMemory, typename TickFn>
    void RecordDeviceWrite(const DeviceMemory& device_memory, std::uint64_t device_addr,
                           std::uint64_t size, TickFn&& get_tick,
                           CommandClass kind = CommandClass::CpuWrite,
                           AccessStage stage = AccessStage::Host,
                           WriteCertainty certainty = WriteCertainty::PossiblePartial,
                           bool skip_during_mapping_invalidation = true) {
        if (!DependenciesEnabled()) [[likely]] {
            return;
        }
        if (skip_during_mapping_invalidation && IsMappingInvalidationActive()) {
            return;
        }
        ScopedDependencyCommand cmd(m_dependencies.get(),
                                    CommandDescriptor{
                                        .kind = kind,
                                        .tick = static_cast<std::uint64_t>(get_tick()),
                                        .mapping_gen = MappingGeneration(),
                                    });
        if (cmd.Owns()) {
            m_dependencies->AddDeviceAccess(device_memory, device_addr, size, AccessIntent::Write,
                                            stage, {}, {}, certainty);
        }
    }

    /// Returns Verify when built with NXEMU_COHERENCE_OBSERVER, otherwise Off.
    [[nodiscard]] static constexpr ManagerMode DefaultMode() noexcept {
#ifdef NXEMU_COHERENCE_OBSERVER
        return ManagerMode::Verify;
#else
        return ManagerMode::Off;
#endif
    }

    /// Records a mapping change (map/unmap/remap) and bumps the mapping generation (Invariant I3).
    std::uint64_t OnMappingChanged();

    /// Tracks SMMU multi-mapping aliases per physical page (Invariant I5).
    void OnAliasMapped(std::uint64_t physical_page);
    void OnAliasReleased(std::uint64_t physical_page);
    [[nodiscard]] bool IsAliasedPage(std::uint64_t physical_page) const noexcept;

    // --- Wave R1: Unified lock-free device-space hints (replaces BufferCache::gpu_write_history,
    //     BufferCache::gpu_modified_pages, and dual BufferCache/TextureCache::compute_writes) ---

    void MarkGpuWriteHistory(std::uint64_t device_addr, std::uint64_t size) noexcept {
        m_gpu_write_history->Mark(device_addr, size);
    }
    [[nodiscard]] bool MayHaveGpuWriteHistory(std::uint64_t device_addr,
                                              std::uint64_t size) const noexcept {
        return m_gpu_write_history->MayHaveWrites(device_addr, size);
    }

    void MarkComputeWrite(std::uint64_t device_addr, std::uint64_t size) noexcept {
        m_compute_writes->Mark(device_addr, size);
    }
    [[nodiscard]] bool MayHaveComputeWrites(std::uint64_t device_addr,
                                            std::uint64_t size) const noexcept {
        return m_compute_writes->MayHaveWrites(device_addr, size);
    }
    [[nodiscard]] std::uint64_t ComputeWriteEpoch() const noexcept {
        return m_compute_writes->Epoch();
    }

    /// What the caches wrote back to guest memory, for the copies that others keep of it.
    [[nodiscard]] GuestReadbacks& Readbacks() noexcept {
        return m_guest_readbacks;
    }

    [[nodiscard]] bool AnyGpuModifiedDevicePages(std::uint64_t device_addr,
                                                 std::uint64_t size) const noexcept {
        return m_gpu_modified_device_pages->Any(device_addr, size);
    }

    // --- Wave R2: Unified BufferCache GPU-modified & pending-download ranges ---

    using BufferModifiedPagesCallback =
        GpuModifiedRanges<std::uint64_t, kPageSize>::OnPages;

    void SetBufferGpuModifiedOnPages(BufferModifiedPagesCallback on_pages);

    void AddBufferGpuModifiedRange(std::uint64_t addr, std::uint64_t size) {
        if (size == 0) {
            return;
        }
        m_buffer_gpu_modified_ranges.Add(addr, size);
    }

    void SubtractBufferGpuModifiedRange(std::uint64_t addr, std::uint64_t size) {
        if (size == 0) {
            return;
        }
        m_buffer_gpu_modified_ranges.Subtract(addr, size);
    }

    void SubtractBufferGpuModifiedRangeDeferred(std::uint64_t addr, std::uint64_t size) {
        if (size == 0) {
            return;
        }
        m_defer_device_page_clear = true;
        m_buffer_gpu_modified_ranges.Subtract(addr, size);
        m_defer_device_page_clear = false;
    }

    void SyncBufferGpuModifiedDevicePages(std::uint64_t addr, std::uint64_t size);

    [[nodiscard]] bool HasBufferGpuModifiedRanges() const noexcept {
        return !m_buffer_gpu_modified_ranges.Empty();
    }

    [[nodiscard]] bool IsBufferRegionGpuModified(std::uint64_t addr, std::uint64_t size) const {
        if (m_buffer_gpu_modified_ranges.Empty() || size == 0) {
            return false;
        }
        bool is_dirty = false;
        m_buffer_gpu_modified_ranges.ForEachInRange(
            addr, size, [&](std::uint64_t, std::uint64_t) { is_dirty = true; });
        return is_dirty;
    }

    template <typename Func>
    void ForEachBufferGpuModifiedInRange(std::uint64_t addr, std::uint64_t size,
                                         Func&& func) const {
        m_buffer_gpu_modified_ranges.ForEachInRange(addr, size, std::forward<Func>(func));
    }

    template <typename Func>
    void ForEachBufferGpuModifiedNotInRange(std::uint64_t addr, std::uint64_t size,
                                            Func&& func) const {
        m_buffer_gpu_modified_ranges.ForEachNotInRange(addr, size, std::forward<Func>(func));
    }

    void AddBufferUncommittedGpuWrite(std::uint64_t addr, std::uint64_t size) {
        if (size != 0) {
            m_buffer_uncommitted_gpu_ranges.Add(addr, size);
        }
    }

    void AddBufferUntrackedGpuWrite(std::uint64_t addr, std::uint64_t size) {
        if (size != 0) {
            m_buffer_untracked_gpu_writes.Add(addr, size);
        }
    }

    void SubtractBufferUntrackedGpuWrite(std::uint64_t addr, std::uint64_t size) {
        if (size != 0) {
            m_buffer_untracked_gpu_writes.Subtract(addr, size);
        }
    }

    template <typename Func>
    void ForEachBufferUntrackedGpuWriteInRange(std::uint64_t addr, std::uint64_t size,
                                               Func&& func) const {
        m_buffer_untracked_gpu_writes.ForEachInRange(addr, size, std::forward<Func>(func));
    }

    void CancelBufferPendingGpuRanges(std::uint64_t addr, std::uint64_t size);

    [[nodiscard]] bool HasUncommittedBufferFlushes() const noexcept {
        return !m_buffer_uncommitted_gpu_ranges.Empty() || !m_buffer_committed_gpu_ranges.empty();
    }

    void AccumulateBufferFlushes();

    [[nodiscard]] bool HasCommittedBufferFlushes() const noexcept {
        return !m_buffer_committed_gpu_ranges.empty();
    }

    void CoalesceCommittedBufferFlushes();

    template <typename Func>
    void ForEachCommittedBufferFlush(Func&& func) const {
        for (const Common::RangeSet<std::uint64_t>& range_set : m_buffer_committed_gpu_ranges) {
            range_set.ForEach(func);
        }
    }

    void ClearCommittedBufferFlushes() {
        m_buffer_committed_gpu_ranges.clear();
    }

    /// Retires a downloaded buffer range against any newer uncommitted/committed GPU writes,
    /// calling `on_clean_range(clean_start, clean_end)` for each byte range truly synced to guest.
    template <typename Func>
    void RetireBufferDownloadedRange(std::uint64_t start, std::uint64_t size,
                                     Func&& on_clean_range) {
        if (size == 0) {
            return;
        }
        if (!HasUncommittedBufferFlushes()) {
            on_clean_range(start, start + size);
            return;
        }
        m_buffer_downloaded_scratch.Clear();
        m_buffer_downloaded_scratch.Add(start, size);
        const auto keep = [&](std::uint64_t keep_start, std::uint64_t keep_end) {
            m_buffer_downloaded_scratch.Subtract(keep_start, keep_end - keep_start);
        };
        m_buffer_uncommitted_gpu_ranges.ForEachInRange(start, size, keep);
        for (const Common::RangeSet<std::uint64_t>& committed : m_buffer_committed_gpu_ranges) {
            committed.ForEachInRange(start, size, keep);
        }
        m_buffer_downloaded_scratch.ForEach(std::forward<Func>(on_clean_range));
    }

    [[nodiscard]] bool IsBufferGpuModifiedRegionProtected(std::uint64_t addr,
                                                          std::uint64_t size) const {
        return AreAllRangesProtected(
            ProtectedDomain::Buffer, addr, size,
            [this](std::uint64_t a, std::uint64_t s, auto&& cb) {
                m_buffer_gpu_modified_ranges.ForEachInRange(a, s, cb);
            });
    }

    // --- Wave R3: Unified protected-download tracker (Buffer & Image) ---

    enum class ProtectedDomain : std::uint8_t {
        Buffer = 0,
        Image = 1,
        Count = 2,
    };

    void ProtectDownloads(ProtectedDomain domain,
                          std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    void ReleaseProtectedDownloads(ProtectedDomain domain,
                                   std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges);
    [[nodiscard]] bool AwaitsProtectedDownload(ProtectedDomain domain, std::uint64_t device_addr,
                                               std::uint64_t size) const noexcept;
    [[nodiscard]] bool AwaitsProtectedBufferOrImageDownload(std::uint64_t device_addr,
                                                            std::uint64_t size) const noexcept {
        return AwaitsProtectedDownload(ProtectedDomain::Buffer, device_addr, size) ||
               AwaitsProtectedDownload(ProtectedDomain::Image, device_addr, size);
    }
    [[nodiscard]] bool AwaitsAnyProtectedDownload(std::uint64_t device_addr,
                                                  std::uint64_t size) const noexcept {
        return AwaitsProtectedBufferOrImageDownload(device_addr, size) ||
               AnyQueryProtectedResultPages(device_addr, size);
    }

    // --- Wave R5: Unified query-result page tracking ---

    void SetQueryActiveAsyncPage(std::uint64_t page) noexcept {
        m_query_active_async_pages->Set(page, kPageSize);
    }
    void ClearQueryActiveAsyncPage(std::uint64_t page) noexcept {
        m_query_active_async_pages->Clear(page, kPageSize);
    }
    [[nodiscard]] bool AnyQueryActiveAsyncPages(std::uint64_t device_addr,
                                                std::uint64_t size) const noexcept {
        return m_query_active_async_pages->Any(device_addr, size);
    }

    void SetQueryProtectedResultPage(std::uint64_t page) noexcept {
        m_query_protected_result_pages->Set(page, kPageSize);
    }
    void ClearQueryProtectedResultPage(std::uint64_t page) noexcept {
        m_query_protected_result_pages->Clear(page, kPageSize);
    }
    [[nodiscard]] bool AnyQueryProtectedResultPages(std::uint64_t device_addr,
                                                    std::uint64_t size) const noexcept {
        return m_query_protected_result_pages->Any(device_addr, size);
    }

    void SetQueryHeldResultPage(std::uint64_t page) noexcept {
        m_query_held_result_pages->Set(page, kPageSize);
    }
    void ClearQueryHeldResultPage(std::uint64_t page) noexcept {
        m_query_held_result_pages->Clear(page, kPageSize);
    }
    [[nodiscard]] bool IsQueryHeldResultPage(std::uint64_t page) const noexcept {
        return m_query_held_result_pages->Any(page, 1);
    }
    void WaitProtectedDownload(ProtectedDomain domain, std::uint64_t device_addr,
                               std::uint64_t size) const noexcept;
    [[nodiscard]] bool IsRangeProtected(ProtectedDomain domain, std::uint64_t start,
                                        std::uint64_t end) const;
    template <typename RangeIterator>
    [[nodiscard]] bool AreAllRangesProtected(ProtectedDomain domain, std::uint64_t device_addr,
                                             std::uint64_t size,
                                             RangeIterator&& for_each_range) const {
        const ProtectedLane& lane = m_protected[static_cast<std::size_t>(domain)];
        std::scoped_lock lk{lane.mutex};
        bool covered = true;
        for_each_range(device_addr, size, [&](std::uint64_t start, std::uint64_t end) {
            if (!covered) {
                return;
            }
            std::uint64_t cursor = start;
            lane.ranges.ForEachInRange(start, end - start,
                                       [&](std::uint64_t begin, std::uint64_t last, std::int32_t) {
                                           if (begin > cursor) {
                                               covered = false;
                                           }
                                           cursor = std::max(cursor, last);
                                       });
            if (cursor < end) {
                covered = false;
            }
        });
        return covered;
    }

    // --- Verify-mode physical-page tracking helpers (used when ManagerMode::Verify is active) ---

    template <typename DeviceMemory>
    void OnDeviceRange(DeviceMemory& memory, RangeEvent event, std::uint64_t device_addr,
                       std::uint64_t size) {
        if (size == 0 || !m_active_page_bits) {
            return;
        }
        if (event == RangeEvent::ImageGpuWrite) {
            if (m_aliased_page_count.load(std::memory_order_acquire) == 0) {
                return;
            }
            const std::uint64_t p0 = memory.GetPhysicalRawAddressFromDAddr(device_addr);
            if (p0 != 0 && IsAliasedPage(p0 >> kPageBits)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (size > 1) {
                const std::uint64_t p1 =
                    memory.GetPhysicalRawAddressFromDAddr(device_addr + size - 1);
                if (p1 != 0 && IsAliasedPage(p1 >> kPageBits)) {
                    m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return;
        }
        if (event != RangeEvent::BufferGpuWrite && event != RangeEvent::QueryReportWrite &&
            event != RangeEvent::Unmap &&
            m_active_gpu_pages.load(std::memory_order_acquire) == 0) {
            if (event == RangeEvent::GuestDownload) {
                m_guest_downloads.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        const std::uint64_t page_end = (device_addr | (kPageSize - 1)) + 1;
        if (device_addr + size <= page_end) {
            const std::uint64_t physical = memory.GetPhysicalRawAddressFromDAddr(device_addr);
            if (physical != 0) {
                const PhysPiece piece{
                    .page = physical >> kPageBits,
                    .begin = static_cast<std::uint32_t>(device_addr & (kPageSize - 1)),
                    .end = static_cast<std::uint32_t>(
                        (((device_addr + size - 1) & (kPageSize - 1)) + 1)),
                };
                RecordPieces(event, {&piece, 1});
            }
            return;
        }
        std::vector<PhysPiece>& pieces = ThreadScratch();
        CollectPieces(memory, device_addr, size, pieces);
        RecordPieces(event, pieces);
    }

    struct CpuWriteCheck {
        bool has_exact_gpu_data = false;
        bool has_page_gpu_data = false;
        bool can_skip_coarse_flush = false;
    };

    template <typename DeviceMemory>
    CpuWriteCheck CheckDeviceCpuWrite(DeviceMemory& memory, std::uint64_t device_addr,
                                      std::uint64_t size, bool legacy_tracker_gpu_modified,
                                      bool legacy_keeps_gpu_data, bool verify_mode) {
        CpuWriteCheck out{};
        if (size == 0 || !m_active_page_bits) {
            return out;
        }
        // Mapping invalidations (Map/Unmap) drop one virtual view without overwriting guest RAM;
        // Unmap already updated physical state while preserving aliased pages.
        if (IsMappingInvalidationActive()) {
            return out;
        }
        if (m_active_gpu_pages.load(std::memory_order_acquire) == 0) {
            m_cpu_writes.fetch_add(1, std::memory_order_relaxed);
            if (legacy_tracker_gpu_modified) {
                out.can_skip_coarse_flush = true;
                m_conservative_avoided.fetch_add(1, std::memory_order_relaxed);
            }
            return out;
        }
        const std::uint64_t page_end = (device_addr | (kPageSize - 1)) + 1;
        if (device_addr + size <= page_end) {
            const std::uint64_t physical = memory.GetPhysicalRawAddressFromDAddr(device_addr);
            if (physical == 0) {
                m_cpu_writes.fetch_add(1, std::memory_order_relaxed);
                return out;
            }
            const std::uint64_t page = physical >> kPageBits;
            if (!TestActivePage(page)) {
                m_cpu_writes.fetch_add(1, std::memory_order_relaxed);
                if (legacy_tracker_gpu_modified) {
                    out.can_skip_coarse_flush = true;
                    m_conservative_avoided.fetch_add(1, std::memory_order_relaxed);
                }
                return out;
            }
            const PhysPiece piece{
                .page = page,
                .begin = static_cast<std::uint32_t>(device_addr & (kPageSize - 1)),
                .end = static_cast<std::uint32_t>(
                    (((device_addr + size - 1) & (kPageSize - 1)) + 1)),
            };
            return EvaluateCpuWritePieces({&piece, 1}, legacy_tracker_gpu_modified,
                                          legacy_keeps_gpu_data, verify_mode);
        }
        std::vector<PhysPiece>& pieces = ThreadScratch();
        CollectPieces(memory, device_addr, size, pieces);
        return EvaluateCpuWritePieces(pieces, legacy_tracker_gpu_modified, legacy_keeps_gpu_data,
                                      verify_mode);
    }

    void OnFrame(std::uint64_t report_interval = 600);
    [[nodiscard]] ManagerStats GetStats() const noexcept;

private:
    struct PageState {
        // Most writes cover whole 64-byte blocks. Expand only on sub-block updates.
        std::uint64_t blocks = 0;
        using ByteMask = std::array<std::uint64_t, kPageSize / 64>;
        std::unique_ptr<ByteMask> bytes;
        void Update(std::uint32_t begin, std::uint32_t end, bool written);
        bool Overlaps(std::uint32_t begin, std::uint32_t end) const;
    };

    struct Shard {
        mutable std::mutex mutex;
        FlatPageMap<PageState> pages;
        std::unordered_map<std::uint64_t, std::uint32_t> alias_counts;
    };

    static std::uint32_t& MappingInvalidationDepth() noexcept {
        thread_local std::uint32_t depth = 0;
        return depth;
    }

    static std::vector<PhysPiece>& ThreadScratch() {
        thread_local std::vector<PhysPiece> pieces;
        pieces.clear();
        return pieces;
    }

    template <typename DeviceMemory>
    static void CollectPieces(DeviceMemory& memory, std::uint64_t device_addr, std::uint64_t size,
                              std::vector<PhysPiece>& out) {
        std::uint64_t cursor = device_addr;
        const std::uint64_t end = device_addr + size;
        while (cursor < end) {
            const std::uint64_t page_end = (cursor | (kPageSize - 1)) + 1;
            const std::uint64_t piece_end = page_end < end ? page_end : end;
            const std::uint64_t physical = memory.GetPhysicalRawAddressFromDAddr(cursor);
            if (physical != 0) {
                out.push_back(PhysPiece{
                    .page = physical >> kPageBits,
                    .begin = static_cast<std::uint32_t>(cursor & (kPageSize - 1)),
                    .end = static_cast<std::uint32_t>(((piece_end - 1) & (kPageSize - 1)) + 1),
                });
            }
            cursor = piece_end;
        }
    }

    [[nodiscard]] static std::size_t ShardIndex(std::uint64_t page) noexcept {
        return static_cast<std::size_t>((page ^ (page >> 6)) & (kShardCount - 1));
    }

    void SetActivePageBit(std::uint64_t page) noexcept;
    void ClearActivePageBit(std::uint64_t page) noexcept;
    [[nodiscard]] bool TestActivePage(std::uint64_t page) const noexcept;

    void SetAliasPageBit(std::uint64_t page) noexcept;
    void ClearAliasPageBit(std::uint64_t page) noexcept;

    void RecordPieces(RangeEvent event, std::span<const PhysPiece> pieces);
    CpuWriteCheck EvaluateCpuWritePieces(std::span<const PhysPiece> pieces,
                                         bool legacy_tracker_gpu_modified,
                                         bool legacy_keeps_gpu_data, bool verify_mode);
    void SetPageBytes(Shard& shard, std::uint64_t page, std::uint32_t begin, std::uint32_t end);
    void ClearPageBytes(Shard& shard, std::uint64_t page, std::uint32_t begin, std::uint32_t end);
    void InstallBufferRangePageCallback();

    std::array<Shard, kShardCount> m_shards;

    // Wave R1: Single shared lock-free device-space hint bitmaps.
    std::unique_ptr<GpuWriteHistory<>> m_gpu_write_history;
    std::unique_ptr<ComputeWriteHistory> m_compute_writes;
    std::unique_ptr<AtomicPageBits<>> m_gpu_modified_device_pages;

    GuestReadbacks m_guest_readbacks;

    // Wave R2: Unified buffer GPU-modified and pending-download ranges.
    GpuModifiedRanges<std::uint64_t, kPageSize> m_buffer_gpu_modified_ranges;
    BufferModifiedPagesCallback m_buffer_on_pages;
    bool m_defer_device_page_clear = false;
    Common::RangeSet<std::uint64_t> m_buffer_uncommitted_gpu_ranges;
    std::deque<Common::RangeSet<std::uint64_t>> m_buffer_committed_gpu_ranges;
    Common::RangeSet<std::uint64_t> m_buffer_downloaded_scratch;
    Common::RangeSet<std::uint64_t> m_buffer_untracked_gpu_writes;

    // Wave R3: Unified protected-download lanes (Buffer & Image).
    struct ProtectedLane {
        mutable std::mutex mutex;
        Common::OverlapRangeSet<std::uint64_t> ranges;
        std::unique_ptr<AtomicPageBits<34, 12>> pages =
            std::make_unique<AtomicPageBits<34, 12>>();
        std::atomic<std::uint64_t> epoch{0};
    };
    std::array<ProtectedLane, static_cast<std::size_t>(ProtectedDomain::Count)> m_protected;

    // Wave R5: Unified lock-free query result page bitmaps.
    std::unique_ptr<AtomicPageBits<34, 12>> m_query_active_async_pages;
    std::unique_ptr<AtomicPageBits<34, 12>> m_query_protected_result_pages;
    std::unique_ptr<AtomicPageBits<34, 12>> m_query_held_result_pages;

    // Allocated only when Verify tracking is enabled (saves 256 KiB in default builds).
    std::unique_ptr<std::atomic<std::uint64_t>[]> m_active_page_bits;
    std::unique_ptr<std::atomic<std::uint64_t>[]> m_alias_page_bits;
    std::atomic<std::uint64_t> m_high_active_pages{0};
    std::atomic<std::uint64_t> m_high_alias_pages{0};

    // Lot 2: Lazily allocated physical dependency tracker (null and zero heap cost when disabled).
    std::unique_ptr<PhysicalDependencyTracker> m_dependencies;

    std::atomic<std::uint64_t> m_mapping_generation{1};
    std::atomic<std::uint64_t> m_active_gpu_pages{0};
    std::atomic<std::uint64_t> m_aliased_page_count{0};
    std::atomic<std::uint64_t> m_gpu_writes{0};
    std::atomic<std::uint64_t> m_guest_downloads{0};
    std::atomic<std::uint64_t> m_cpu_writes{0};
    std::atomic<std::uint64_t> m_cpu_writes_over_gpu{0};
    std::atomic<std::uint64_t> m_conservative_avoided{0};
    std::atomic<std::uint64_t> m_verify_missed{0};
    std::atomic<std::uint64_t> m_alias_invalidations{0};
    std::atomic<std::uint64_t> m_mapping_changes{0};
    std::atomic<std::uint64_t> m_frames{0};
};

} // namespace VideoCommon::Coherence
