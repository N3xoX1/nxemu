// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// G1.3: Active Memory Coherency Manager (docs/gpu-ir-coherence-contract.md, sections 5.1-5.9).
//
// Physical-page keyed, 64-shard concurrent state machine with:
//   - exact 4 KiB per-page lock-free atomic bitmaps (active GPU pages & SMMU aliases, 128 KiB each
//     for 4 GiB + overflow atomics for >4 GiB Switch 2 physical space), cleared immediately when a
//     page becomes clean so clean pages never touch a shard lock or hash table;
//   - zero-allocation flat open-addressed shard maps with backward-shift deletion and slot reuse;
//   - 4-byte granule masks on active GPU-written pages (Invariant I7).
//
// Replaces the standalone debug Observer: `ManagerMode::Verify` (or build flag
// `NXEMU_COHERENCE_OBSERVER`) runs side-by-side verification and reports to `NXEMU_COHERENCE_REPORT`.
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

#include "yuzu_common/alignment.h"
#include "yuzu_common/range_sets.h"
#include "yuzu_video_core/buffer_cache/gpu_modified_ranges.h"
#include "yuzu_video_core/coherence/contract.h"
#include "yuzu_video_core/gpu_write_history.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"

namespace VideoCommon::Coherence {

enum class ManagerMode : std::uint8_t {
    Off = 0,
    Verify = 1,
    Active = 2,
};

/// Piece of a physical page touched by a translated device range.
struct PhysPiece {
    std::uint64_t page = 0;  ///< physical address >> 12
    std::uint32_t begin = 0; ///< byte offset in [0, 4096)
    std::uint32_t end = 0;   ///< byte offset in (begin, 4096]
};

/// Declared memory accesses for a command or IR recording batch (contract sections 5.6 & 5.7).
struct MemoryAccessSet {
    std::vector<PhysRange> reads;
    std::vector<PhysRange> writes;
    std::vector<PhysRange> unknown_writes; ///< Conservative bounds for unknown-extent stores (5.7)
};

/// Coherency decision produced outside the draw by Declare().
struct CoherencyDecision {
    bool needs_gpu_barrier = false;
    bool needs_alias_invalidation = false;
    bool has_unknown_write = false;
    TimelinePoint wait_point{};
    MappingGeneration mapping_generation = 0;
};

/// Visibility actions computed by MakeVisible(range, consumer).
struct VisibilityAction {
    bool needs_timeline_wait = false;
    bool needs_guest_download = false;
    bool needs_gpu_barrier = false;
    bool needs_alias_invalidation = false;
    bool covered_by_unknown_write = false;
    TimelinePoint wait_point{};
    RepresentationState state = RepresentationState::Valid;
};

struct ManagerStats {
    std::uint64_t gpu_writes = 0;
    std::uint64_t unknown_writes = 0;
    std::uint64_t guest_downloads = 0;
    std::uint64_t cpu_writes = 0;
    std::uint64_t cpu_writes_over_gpu = 0;
    std::uint64_t conservative_avoided = 0;
    std::uint64_t verify_missed = 0;
    std::uint64_t alias_invalidations = 0;
    std::uint64_t mapping_changes = 0;
    std::uint64_t declarations = 0;
    std::uint64_t active_gpu_pages = 0;
};

/// Zero-allocation open-addressed map with backward-shift deletion and slot reuse.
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
    static constexpr std::uint32_t kGranuleBits = 2; // 4-byte granules (1024 per 4 KiB page)
    static constexpr std::uint32_t kGranulesPerPage = 4096 >> kGranuleBits;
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

    explicit Manager(ResourceLifetimeManager* lifetime = nullptr);
    ~Manager() = default;

    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;

    /// Parses NXEMU_COHERENCE_MANAGER (unset/0 -> Off unless NXEMU_COHERENCE_OBSERVER is defined,
    /// verify -> Verify, 1/active -> Active).
    [[nodiscard]] static ManagerMode ParseEnvMode() noexcept;

    void AttachLifetimeManager(ResourceLifetimeManager* lifetime) noexcept {
        m_lifetime = lifetime;
    }

    // --- Contract 5.6 Questions (Physical Address Space) ---

    /// Lock-free exact-page conservative query: false guarantees no active GPU/query/unknown write overlaps `range`.
    [[nodiscard]] bool MayBeGpuWritten(PhysRange range) const noexcept;

    /// Exact 4-byte granule query across shards.
    [[nodiscard]] bool HasGpuDataExact(PhysRange range) const;

    /// Merged timeline point of all pending GPU/Query/DMA/Unknown writes overlapping `range`.
    [[nodiscard]] TimelinePoint PendingWrites(PhysRange range) const;

    /// Computes required visibility actions for `consumer` reading `range` (contract 5.3 & 5.6).
    [[nodiscard]] VisibilityAction MakeVisible(PhysRange range, Agent consumer,
                                               const TimelinePoint& completed_now,
                                               bool commit_visibility = false);

    /// Declares reads, exact writes, and unknown-extent writes for a command/batch outside the draw.
    [[nodiscard]] CoherencyDecision Declare(Agent writer, const MemoryAccessSet& accesses,
                                            const TimelinePoint& completion);

    /// Records a write or lifecycle event on a physical range (enforces I1, I2, I5, I6, I7).
    void OnAgentWrite(PhysRange range, Agent writer, const TimelinePoint& completion = {});

    /// Records an unknown-extent conservative write bound (contract 5.7).
    void RecordUnknownWrite(PhysRange bound, const TimelinePoint& completion);

    /// Clears unknown-extent bounds that have completed and been downloaded/invalidated.
    void ClearUnknownWritesOverlapping(PhysRange range);

    /// Records a mapping change (map/unmap/remap) and bumps the mapping generation (Invariant I3).
    MappingGeneration OnMappingChanged(PhysRange range);
    [[nodiscard]] MappingGeneration CurrentMappingGeneration() const noexcept {
        return m_mapping_generation.load(std::memory_order_acquire);
    }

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

    void SetGpuModifiedDevicePages(std::uint64_t device_addr, std::uint64_t size) noexcept {
        m_gpu_modified_device_pages->Set(device_addr, size);
    }
    void ClearGpuModifiedDevicePages(std::uint64_t device_addr, std::uint64_t size) noexcept {
        m_gpu_modified_device_pages->Clear(device_addr, size);
    }
    [[nodiscard]] bool AnyGpuModifiedDevicePages(std::uint64_t device_addr,
                                                 std::uint64_t size) const noexcept {
        return m_gpu_modified_device_pages->Any(device_addr, size);
    }

    // --- Wave R2: Unified BufferCache GPU-modified & pending-download ranges (replaces
    //     gpu_modified_ranges, uncommitted_gpu_modified_ranges, committed_gpu_modified_ranges,
    //     downloaded_ranges, and untracked_gpu_writes in BufferCache) ---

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

    // --- Wave R3: Unified protected-download tracker (replaces duplicated protected_downloads,
    //     protected_download_pages, protected_downloads_mutex and protected_download_epoch in both
    //     BufferCache and TextureCache) ---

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

    // --- Wave R5: Unified query-result page tracking (replaces QueryCache::active_async_pages,
    //     QueryCache::protected_result_pages, QueryCache::held_result_pages, and
    //     RasterizerMetal::m_protected_result_pages) ---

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

    // --- Device-Memory View Helpers (for BufferCache / TextureCache / DeviceMemoryManager) ---

    template <typename DeviceMemory>
    void OnDeviceRange(DeviceMemory& memory, RangeEvent event, std::uint64_t device_addr,
                       std::uint64_t size, const TimelinePoint& completion = {}) {
        if (size == 0) {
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
                RecordSinglePiece(event, piece, completion);
            }
            return;
        }
        std::vector<PhysPiece>& pieces = ThreadScratch();
        CollectPieces(memory, device_addr, size, pieces);
        RecordPieces(event, pieces, completion);
    }

    /// Evaluates a guest CPU write on a device range.
    /// `can_skip_coarse_flush` is true ONLY when the entire 4 KiB page(s) touched by the write
    /// have NO active GPU data and NO unknown-write bound (preserving Invariant I7 for WordManager).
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
        if (size == 0) {
            return out;
        }
        if (m_active_gpu_pages.load(std::memory_order_acquire) == 0 &&
            m_unknown_write_count.load(std::memory_order_acquire) == 0) {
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
            // Exact 4 KiB lock-free fast path: if this page has no active GPU bit and no unknown
            // writes exist, skip shard locking and map lookup completely (~1 ns).
            if (!TestActivePage(page) &&
                m_unknown_write_count.load(std::memory_order_acquire) == 0) {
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
            return EvaluateSingleCpuWrite(piece, legacy_tracker_gpu_modified, legacy_keeps_gpu_data,
                                          verify_mode);
        }
        std::vector<PhysPiece>& pieces = ThreadScratch();
        CollectPieces(memory, device_addr, size, pieces);
        return EvaluateCpuWritePieces(pieces, legacy_tracker_gpu_modified, legacy_keeps_gpu_data,
                                      verify_mode);
    }

    void OnFrame(std::uint64_t report_interval = 600);
    [[nodiscard]] ManagerStats GetStats() const noexcept;
    void Reset();

private:
    using GranuleMask = std::array<std::uint64_t, kGranulesPerPage / 64>; // 16 * 8 = 128 bytes

    struct PageState {
        GranuleMask gpu_granules{};
        TimelinePoint pending_write{};
        WriteState write_state = WriteState::Visible;
        Agent last_writer = Agent::GuestCpu;
    };

    struct Shard {
        mutable std::mutex mutex;
        FlatPageMap<PageState> pages;
        std::unordered_map<std::uint64_t, std::uint32_t> alias_counts;
    };

    struct UnknownBound {
        PhysRange range;
        TimelinePoint completion;
    };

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
    [[nodiscard]] bool TestActiveRange(PhysRange range) const noexcept;

    void SetAliasPageBit(std::uint64_t page) noexcept;
    void ClearAliasPageBit(std::uint64_t page) noexcept;

    void RecordSinglePiece(RangeEvent event, const PhysPiece& piece,
                           const TimelinePoint& completion);
    void RecordPieces(RangeEvent event, const std::vector<PhysPiece>& pieces,
                      const TimelinePoint& completion);
    CpuWriteCheck EvaluateSingleCpuWrite(const PhysPiece& piece, bool legacy_tracker_gpu_modified,
                                         bool legacy_keeps_gpu_data, bool verify_mode);
    CpuWriteCheck EvaluateCpuWritePieces(const std::vector<PhysPiece>& pieces,
                                         bool legacy_tracker_gpu_modified,
                                         bool legacy_keeps_gpu_data, bool verify_mode);
    void SetPageGranules(Shard& shard, std::uint64_t page, std::uint32_t begin, std::uint32_t end,
                         Agent writer, const TimelinePoint& completion);
    void ClearPageGranules(Shard& shard, std::uint64_t page, std::uint32_t begin,
                           std::uint32_t end);
    [[nodiscard]] bool HasUnknownWriteOverlapping(PhysRange range) const;
    [[nodiscard]] TimelinePoint PendingUnknownWrites(PhysRange range) const;

    void InstallBufferRangePageCallback();

    ResourceLifetimeManager* m_lifetime = nullptr;
    std::array<Shard, kShardCount> m_shards;

    // Wave R1: Single shared lock-free device-space hint bitmaps (replaces 4 legacy cache bitmaps).
    std::unique_ptr<GpuWriteHistory<>> m_gpu_write_history;
    std::unique_ptr<ComputeWriteHistory> m_compute_writes;
    std::unique_ptr<AtomicPageBits<>> m_gpu_modified_device_pages;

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

    // Wave R5: Unified lock-free query result page bitmaps (replaces 4 cache/rasterizer bitmaps).
    std::unique_ptr<AtomicPageBits<34, 12>> m_query_active_async_pages;
    std::unique_ptr<AtomicPageBits<34, 12>> m_query_protected_result_pages;
    std::unique_ptr<AtomicPageBits<34, 12>> m_query_held_result_pages;

    // Exact 4 KiB per-page lock-free bitmaps (128 KiB each for 4 GiB, plus >4 GiB overflow counters).
    std::unique_ptr<std::atomic<std::uint64_t>[]> m_active_page_bits;
    std::unique_ptr<std::atomic<std::uint64_t>[]> m_alias_page_bits;
    std::atomic<std::uint64_t> m_high_active_pages{0};
    std::atomic<std::uint64_t> m_high_alias_pages{0};

    mutable std::mutex m_unknown_mutex;
    std::vector<UnknownBound> m_unknown_writes;
    std::atomic<std::uint32_t> m_unknown_write_count{0};

    std::atomic<MappingGeneration> m_mapping_generation{1};
    std::atomic<std::uint64_t> m_active_gpu_pages{0};
    std::atomic<std::uint64_t> m_aliased_page_count{0};
    std::atomic<std::uint64_t> m_gpu_writes{0};
    std::atomic<std::uint64_t> m_unknown_write_events{0};
    std::atomic<std::uint64_t> m_guest_downloads{0};
    std::atomic<std::uint64_t> m_cpu_writes{0};
    std::atomic<std::uint64_t> m_cpu_writes_over_gpu{0};
    std::atomic<std::uint64_t> m_conservative_avoided{0};
    std::atomic<std::uint64_t> m_verify_missed{0};
    std::atomic<std::uint64_t> m_alias_invalidations{0};
    std::atomic<std::uint64_t> m_mapping_changes{0};
    std::atomic<std::uint64_t> m_declarations{0};
    std::atomic<std::uint64_t> m_frames{0};
};

} // namespace VideoCommon::Coherence
