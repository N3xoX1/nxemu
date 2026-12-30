// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <span>

#include <cstdint>

namespace VideoCommon {

struct DirtyByteSpan {
    uint32_t begin{};
    uint32_t end{};

    bool operator==(const DirtyByteSpan&) const = default;
};

/// Byte ranges of an image written by the GPU thread since its last upload, relative to its base
/// address. Only exact while the image is tracked: an image that is not tracked is always full.
/// Past MaxSpans the two closest ranges are merged, so the ranges can cover more than the writes
/// but never less.
class DirtySpanTracker {
public:
    static constexpr size_t MaxSpans = 8;

    constexpr void Clear() noexcept {
        count = 0;
        full_dirty = false;
    }

    constexpr void MarkFull() noexcept {
        count = 0;
        full_dirty = true;
    }

    [[nodiscard]] constexpr bool IsFull() const noexcept {
        return full_dirty;
    }

    [[nodiscard]] constexpr bool Empty() const noexcept {
        return !full_dirty && count == 0;
    }

    /// Sorted, disjoint and not touching each other
    [[nodiscard]] constexpr std::span<const DirtyByteSpan> Spans() const noexcept {
        return std::span<const DirtyByteSpan>(spans.data(), count);
    }

    constexpr void Add(uint32_t begin, uint32_t end) noexcept {
        if (full_dirty || begin >= end) {
            return;
        }
        // Uploads mostly move forward: extend the last range without searching
        if (count != 0 && begin >= spans[count - 1].begin && begin <= spans[count - 1].end) {
            spans[count - 1].end = (std::max)(spans[count - 1].end, end);
            return;
        }
        size_t first = 0;
        while (first < count && spans[first].end < begin) {
            ++first;
        }
        size_t last = first;
        while (last < count && spans[last].begin <= end) {
            begin = (std::min)(begin, spans[last].begin);
            end = (std::max)(end, spans[last].end);
            ++last;
        }
        if (last == first) {
            for (size_t i = count; i > first; --i) {
                spans[i] = spans[i - 1];
            }
            ++count;
        } else {
            for (size_t i = last; i < count; ++i) {
                spans[first + 1 + i - last] = spans[i];
            }
            count = static_cast<uint8_t>(count - (last - first - 1));
        }
        spans[first] = DirtyByteSpan{.begin = begin, .end = end};
        if (count > MaxSpans) {
            MergeClosest();
        }
    }

private:
    constexpr void MergeClosest() noexcept {
        size_t closest = 0;
        for (size_t i = 1; i + 1 < count; ++i) {
            if (spans[i + 1].begin - spans[i].end <
                spans[closest + 1].begin - spans[closest].end) {
                closest = i;
            }
        }
        spans[closest].end = spans[closest + 1].end;
        for (size_t i = closest + 1; i + 1 < count; ++i) {
            spans[i] = spans[i + 1];
        }
        --count;
    }

    /// One more than MaxSpans, used while inserting
    std::array<DirtyByteSpan, MaxSpans + 1> spans{};
    uint8_t count{0};
    bool full_dirty{true};
};

} // namespace VideoCommon
