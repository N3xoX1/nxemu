// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

namespace VideoCommon {

struct DeferredRange {
    uint64_t addr{};
    uint64_t size{};

    bool operator==(const DeferredRange&) const = default;
};

[[nodiscard]] inline uint64_t SaturatingRangeEnd(uint64_t addr, uint64_t size) noexcept {
    constexpr uint64_t max_u64 = std::numeric_limits<uint64_t>::max();
    return size > max_u64 - addr ? max_u64 : addr + size;
}

[[nodiscard]] inline bool RangesOverlap(uint64_t a_addr, uint64_t a_size, uint64_t b_addr,
                                        uint64_t b_size) noexcept {
    if (a_size == 0 || b_size == 0) {
        return false;
    }
    const uint64_t a_end = SaturatingRangeEnd(a_addr, a_size);
    const uint64_t b_end = SaturatingRangeEnd(b_addr, b_size);
    return a_addr < b_end && b_addr < a_end;
}

[[nodiscard]] inline bool RangeContains(uint64_t outer_addr, uint64_t outer_size,
                                        uint64_t inner_addr, uint64_t inner_size) noexcept {
    if (inner_size == 0) {
        return true;
    }
    if (outer_size == 0) {
        return false;
    }
    const uint64_t outer_end = SaturatingRangeEnd(outer_addr, outer_size);
    const uint64_t inner_end = SaturatingRangeEnd(inner_addr, inner_size);
    return outer_addr <= inner_addr && inner_end <= outer_end;
}

/// Tracks compute dispatches deferred while their native GPU pipeline compiles.
///
/// Shared across backends (Vulkan, Metal). The fast path is a single lock-free atomic load
/// (Empty() == true) whenever no compute pipelines are pending. When entries are queued,
/// read/write/unmap hazards extract affected entries (plus transitive earlier dependencies)
/// in FIFO order so CPU readbacks, indirect arguments, DMA copies, and one-shot bakes stay exact.
template <typename Payload>
class DeferredComputeTracker {
public:
    static constexpr size_t DefaultMaxEntries = 64;

    struct Entry {
        const void* pipeline_tag{};
        int32_t channel_id{};
        std::vector<DeferredRange> written_ranges;
        std::vector<DeferredRange> read_only_ranges;
        Payload payload{};
    };

    [[nodiscard]] bool Empty() const noexcept {
        return count.load(std::memory_order_acquire) == 0;
    }

    [[nodiscard]] size_t Size() const noexcept {
        return count.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool OverlapsWritten(uint64_t addr, uint64_t size) const {
        if (size == 0 || Empty()) {
            return false;
        }
        std::scoped_lock lock{mutex};
        for (const Entry& entry : entries) {
            if (AnyOverlaps(entry.written_ranges, addr, size)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool OverlapsAny(uint64_t addr, uint64_t size) const {
        if (size == 0 || Empty()) {
            return false;
        }
        std::scoped_lock lock{mutex};
        for (const Entry& entry : entries) {
            if (AnyOverlaps(entry.written_ranges, addr, size) ||
                AnyOverlaps(entry.read_only_ranges, addr, size)) {
                return true;
            }
        }
        return false;
    }

    /// Queues a deferred dispatch in strict FIFO order without dropping or superseding
    /// earlier dispatches (multi-pass / iterative writes to the same buffer must all run).
    [[nodiscard]] bool TryEnqueue(Entry&& entry, size_t max_entries = DefaultMaxEntries) {
        if (entry.written_ranges.empty()) {
            return false;
        }
        std::scoped_lock lock{mutex};
        if (entries.size() >= max_entries) {
            return false;
        }
        entries.push_back(std::move(entry));
        count.store(entries.size(), std::memory_order_release);
        return true;
    }

    /// Extracts ready entries in FIFO order without reordering an entry ahead of an
    /// earlier still-compiling entry that writes to a range it reads or writes.
    template <typename IsReady>
    [[nodiscard]] std::vector<Entry> TakeReady(IsReady&& is_ready) {
        std::vector<Entry> ready;
        if (Empty()) {
            return ready;
        }
        std::scoped_lock lock{mutex};
        std::vector<Entry> remaining;
        remaining.reserve(entries.size());
        for (Entry& entry : entries) {
            const bool blocked_by_earlier = std::any_of(
                remaining.begin(), remaining.end(), [&](const Entry& earlier) {
                    return RangesSetOverlap(earlier.written_ranges, entry.written_ranges) ||
                           RangesSetOverlap(earlier.written_ranges, entry.read_only_ranges) ||
                           RangesSetOverlap(earlier.read_only_ranges, entry.written_ranges);
                });
            if (!blocked_by_earlier && is_ready(entry.payload)) {
                ready.push_back(std::move(entry));
            } else {
                remaining.push_back(std::move(entry));
            }
        }
        if (!ready.empty()) {
            entries = std::move(remaining);
            count.store(entries.size(), std::memory_order_release);
        }
        return ready;
    }

    /// Extracts all entries whose written ranges overlap [addr, addr + size), along with
    /// any earlier entries they transitively depend on, in FIFO order.
    [[nodiscard]] std::vector<Entry> TakeForReadHazard(uint64_t addr, uint64_t size) {
        std::vector<Entry> extracted;
        if (size == 0 || Empty()) {
            return extracted;
        }
        std::scoped_lock lock{mutex};
        std::vector<bool> selected(entries.size(), false);
        bool any = false;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (AnyOverlaps(entries[i].written_ranges, addr, size)) {
                selected[i] = true;
                any = true;
            }
        }
        if (!any) {
            return extracted;
        }
        PropagateEarlierDependencies(selected);
        ExtractSelected(selected, extracted);
        return extracted;
    }

    /// Handles a write to [addr, addr + size).
    /// With @p allow_cancel, entries whose written ranges are completely overwritten by
    /// [addr, addr + size) (without overlapping their read-only inputs or any later pending
    /// dependent) are cancelled directly. Only pass it for a GPU-ordered write that has not
    /// happened yet and writes every byte of the range (DMA clear/copy, inline upload).
    /// All other overlapping entries (partial output overwrite, read-only input overwrite,
    /// or a write reported after the fact, like CPU writes gathered from dirty memory)
    /// are extracted in FIFO order to execute before the write reaches the caches.
    [[nodiscard]] std::vector<Entry> TakeForWriteHazard(uint64_t addr, uint64_t size,
                                                        bool allow_cancel = false) {
        std::vector<Entry> extracted;
        if (size == 0 || Empty()) {
            return extracted;
        }
        std::scoped_lock lock{mutex};
        std::vector<bool> to_extract(entries.size(), false);
        std::vector<bool> to_cancel(entries.size(), false);
        bool changed = false;

        for (size_t i = entries.size(); i-- > 0;) {
            const bool hits_write = AnyOverlaps(entries[i].written_ranges, addr, size);
            const bool hits_read = AnyOverlaps(entries[i].read_only_ranges, addr, size);
            if (!hits_write && !hits_read) {
                continue;
            }
            changed = true;
            const bool fully_overwritten = allow_cancel && hits_write && !hits_read &&
                                           AllContainedBy(entries[i].written_ranges, addr, size);
            bool needed_by_later = false;
            if (fully_overwritten) {
                for (size_t j = i + 1; j < entries.size(); ++j) {
                    if (to_cancel[j]) {
                        continue;
                    }
                    if (RangesSetOverlap(entries[i].written_ranges, entries[j].written_ranges) ||
                        RangesSetOverlap(entries[i].written_ranges, entries[j].read_only_ranges)) {
                        needed_by_later = true;
                        break;
                    }
                }
            }
            if (fully_overwritten && !needed_by_later) {
                to_cancel[i] = true;
            } else {
                to_extract[i] = true;
            }
        }
        if (!changed) {
            return extracted;
        }
        PropagateEarlierDependencies(to_extract);
        // Any entry needed by an extracted later entry must be extracted, not cancelled.
        for (size_t i = 0; i < entries.size(); ++i) {
            if (to_extract[i]) {
                to_cancel[i] = false;
            }
        }
        std::vector<Entry> remaining;
        remaining.reserve(entries.size());
        for (size_t i = 0; i < entries.size(); ++i) {
            if (to_extract[i]) {
                extracted.push_back(std::move(entries[i]));
            } else if (!to_cancel[i]) {
                remaining.push_back(std::move(entries[i]));
            }
        }
        entries = std::move(remaining);
        count.store(entries.size(), std::memory_order_release);
        return extracted;
    }

    /// Handles guest memory unmap of [addr, addr + size).
    /// Entries whose outputs overlap the unmapped range are cancelled (must not replay
    /// into unmapped memory). Remaining entries whose read-only inputs overlap are
    /// extracted to execute before the memory disappears.
    [[nodiscard]] std::vector<Entry> TakeForUnmap(uint64_t addr, uint64_t size) {
        std::vector<Entry> extracted;
        if (size == 0 || Empty()) {
            return extracted;
        }
        std::scoped_lock lock{mutex};
        std::vector<bool> to_cancel(entries.size(), false);
        std::vector<bool> to_extract(entries.size(), false);
        bool changed = false;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (AnyOverlaps(entries[i].written_ranges, addr, size)) {
                to_cancel[i] = true;
                changed = true;
            } else if (AnyOverlaps(entries[i].read_only_ranges, addr, size)) {
                to_extract[i] = true;
                changed = true;
            }
        }
        if (!changed) {
            return extracted;
        }
        PropagateEarlierDependencies(to_extract, &to_cancel);
        std::vector<Entry> remaining;
        remaining.reserve(entries.size());
        for (size_t i = 0; i < entries.size(); ++i) {
            if (to_cancel[i]) {
                continue;
            }
            if (to_extract[i]) {
                extracted.push_back(std::move(entries[i]));
            } else {
                remaining.push_back(std::move(entries[i]));
            }
        }
        entries = std::move(remaining);
        count.store(entries.size(), std::memory_order_release);
        return extracted;
    }

    void CancelChannel(int32_t channel_id) {
        if (Empty()) {
            return;
        }
        std::scoped_lock lock{mutex};
        std::erase_if(entries, [channel_id](const Entry& entry) {
            return entry.channel_id == channel_id;
        });
        count.store(entries.size(), std::memory_order_release);
    }

    [[nodiscard]] std::vector<Entry> TakeAll() {
        std::vector<Entry> out;
        if (Empty()) {
            return out;
        }
        std::scoped_lock lock{mutex};
        out = std::move(entries);
        entries.clear();
        count.store(0, std::memory_order_release);
        return out;
    }

    void Clear() {
        std::scoped_lock lock{mutex};
        entries.clear();
        count.store(0, std::memory_order_release);
    }

private:
    static bool AnyOverlaps(const std::vector<DeferredRange>& ranges, uint64_t addr,
                            uint64_t size) noexcept {
        for (const DeferredRange& range : ranges) {
            if (RangesOverlap(range.addr, range.size, addr, size)) {
                return true;
            }
        }
        return false;
    }

    static bool AllContainedBy(const std::vector<DeferredRange>& ranges, uint64_t addr,
                               uint64_t size) noexcept {
        if (ranges.empty()) {
            return false;
        }
        for (const DeferredRange& range : ranges) {
            if (!RangeContains(addr, size, range.addr, range.size)) {
                return false;
            }
        }
        return true;
    }

    static bool RangesSetOverlap(const std::vector<DeferredRange>& lhs,
                                 const std::vector<DeferredRange>& rhs) noexcept {
        for (const DeferredRange& a : lhs) {
            for (const DeferredRange& b : rhs) {
                if (RangesOverlap(a.addr, a.size, b.addr, b.size)) {
                    return true;
                }
            }
        }
        return false;
    }

    void PropagateEarlierDependencies(std::vector<bool>& selected,
                                      const std::vector<bool>* excluded = nullptr) const noexcept {
        for (size_t j = entries.size(); j-- > 0;) {
            if (!selected[j]) {
                continue;
            }
            for (size_t i = 0; i < j; ++i) {
                if (selected[i] || (excluded && (*excluded)[i])) {
                    continue;
                }
                if (RangesSetOverlap(entries[i].written_ranges, entries[j].written_ranges) ||
                    RangesSetOverlap(entries[i].written_ranges, entries[j].read_only_ranges) ||
                    RangesSetOverlap(entries[i].read_only_ranges, entries[j].written_ranges)) {
                    selected[i] = true;
                }
            }
        }
    }

    void ExtractSelected(const std::vector<bool>& selected, std::vector<Entry>& out) {
        std::vector<Entry> remaining;
        remaining.reserve(entries.size());
        for (size_t i = 0; i < entries.size(); ++i) {
            if (selected[i]) {
                out.push_back(std::move(entries[i]));
            } else {
                remaining.push_back(std::move(entries[i]));
            }
        }
        entries = std::move(remaining);
        count.store(entries.size(), std::memory_order_release);
    }

    mutable std::mutex mutex;
    std::vector<Entry> entries;
    std::atomic<size_t> count{0};
};

} // namespace VideoCommon
