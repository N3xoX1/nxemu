// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include <cstdint>
#include "common/range_sets.h"

namespace VideoCommon {

/// The last ranges added to a set. Draws of a batch write the same few buffers again and again:
/// adding a range the set still holds changes nothing. Forget them when the set loses a range.
template <typename AddressType>
class RecentRanges {
public:
    /// True when one of the ranges covers [addr, addr + size)
    [[nodiscard]] bool Covers(AddressType addr, uint64_t size) const noexcept {
        for (const std::pair<AddressType, AddressType>& range : ranges) {
            if (range.first <= addr && addr + size <= range.second) {
                return true;
            }
        }
        return false;
    }

    void Add(AddressType addr, uint64_t size) noexcept {
        ranges[next] = {addr, addr + size};
        next = (next + 1) % ranges.size();
    }

    void Forget() noexcept {
        ranges.fill({});
    }

private:
    std::array<std::pair<AddressType, AddressType>, 4> ranges{};
    size_t next{};
};

/// The bytes the GPU wrote that guest memory doesn't hold yet. Calls on_pages(addr, size, 1)
/// for pages that gain their first range and on_pages(addr, size, -1) for pages that lose
/// their last one.
template <typename AddressType, uint64_t PAGE_SIZE>
class GpuModifiedRanges {
public:
    using OnPages = std::function<void(AddressType, uint64_t, int32_t)>;

    void SetOnPages(OnPages on_pages_) {
        on_pages = std::move(on_pages_);
    }

    void Add(AddressType addr, uint64_t size) {
        if (recent.Covers(addr, size)) {
            return;
        }
        recent.Add(addr, size);
        ranges.Add(addr, size);
        const AddressType pages_start = Common::AlignDown(addr, PAGE_SIZE);
        const AddressType pages_end = Common::AlignUp(addr + size, PAGE_SIZE);
        ForEachGap(pages, pages_start, pages_end, [&](AddressType start, AddressType end) {
            Notify(start, end, 1);
        });
        pages.Add(pages_start, pages_end - pages_start);
    }

    void Subtract(AddressType addr, uint64_t size) {
        recent.Forget();
        ranges.Subtract(addr, size);
        // Only the first and the last page can still hold other ranges
        AddressType pages_start = Common::AlignDown(addr, PAGE_SIZE);
        AddressType pages_end = Common::AlignUp(addr + size, PAGE_SIZE);
        if (pages_start != addr && Intersects(pages_start, PAGE_SIZE)) {
            pages_start += PAGE_SIZE;
        }
        if (pages_end != addr + size && pages_start < pages_end &&
            Intersects(pages_end - PAGE_SIZE, PAGE_SIZE)) {
            pages_end -= PAGE_SIZE;
        }
        if (pages_start >= pages_end) {
            return;
        }
        pages.ForEachInRange(pages_start, pages_end - pages_start,
                             [&](AddressType start, AddressType end) { Notify(start, end, -1); });
        pages.Subtract(pages_start, pages_end - pages_start);
    }

    void Clear() {
        recent.Forget();
        ranges.Clear();
        pages.Clear();
    }

    [[nodiscard]] bool Empty() const {
        return ranges.Empty();
    }

    template <typename Func>
    void ForEachInRange(AddressType addr, uint64_t size, Func&& func) const {
        ranges.ForEachInRange(addr, size, std::forward<Func>(func));
    }

    /// Calls func(start, end) for each part of the range that no GPU written range covers
    template <typename Func>
    void ForEachNotInRange(AddressType addr, uint64_t size, Func&& func) const {
        ForEachGap(ranges, addr, addr + size, std::forward<Func>(func));
    }

private:
    template <typename Func>
    static void ForEachGap(const Common::RangeSet<AddressType>& set, AddressType start,
                           AddressType end, Func&& func) {
        // Collected first: func may change the set
        boost::container::small_vector<std::pair<AddressType, AddressType>, 4> gaps;
        AddressType gap_start = start;
        set.ForEachInRange(start, end - start, [&](AddressType range_start, AddressType range_end) {
            if (gap_start != range_start) {
                gaps.emplace_back(gap_start, range_start);
            }
            gap_start = range_end;
        });
        if (gap_start != end) {
            gaps.emplace_back(gap_start, end);
        }
        for (const auto& [gap_begin, gap_end] : gaps) {
            func(gap_begin, gap_end);
        }
    }

    [[nodiscard]] bool Intersects(AddressType addr, uint64_t size) const {
        bool found = false;
        ranges.ForEachInRange(addr, size, [&](AddressType, AddressType) { found = true; });
        return found;
    }

    void Notify(AddressType start, AddressType end, int32_t delta) {
        if (on_pages) {
            on_pages(start, end - start, delta);
        }
    }

    Common::RangeSet<AddressType> ranges;
    Common::RangeSet<AddressType> pages;
    RecentRanges<AddressType> recent;
    OnPages on_pages;
};

} // namespace VideoCommon
