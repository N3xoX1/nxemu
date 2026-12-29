// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace VideoCommon {

/// Byte ranges written so far by the uploads of a submission, for each buffer. Commands of one
/// command buffer are not ordered without a barrier, so an upload that writes over an earlier one
/// needs a barrier between them.
///
/// Buffers are found with a hash table and ranges with a binary search. Touching ranges are merged,
/// so consecutive uploads keep a single range. Storage is kept between submissions.
template <typename Handle>
class UploadOrderTracker {
public:
    /// Forgets all the writes: a new submission, or a barrier that orders them.
    void Reset() noexcept {
        if (num_buffers == 0) {
            return;
        }
        num_buffers = 0;
        last = NONE;
        if (++generation == 0) {
            // Slots of a past use of this generation would look current
            std::ranges::fill(slots, Slot{});
            generation = 1;
        }
    }

    [[nodiscard]] bool Empty() const noexcept {
        return num_buffers == 0;
    }

    [[nodiscard]] bool Overlaps(Handle handle, std::uint64_t begin, std::uint64_t end) noexcept {
        const std::uint32_t index = Find(handle);
        if (index == NONE || begin >= end) {
            return false;
        }
        const std::vector<Range>& ranges = buffers[index].ranges;
        if (begin >= ranges.back().end) {
            return false;
        }
        // First range that ends after the new one begins
        const typename std::vector<Range>::const_iterator it =
            std::ranges::upper_bound(ranges, begin, {}, &Range::end);
        return it->begin < end;
    }

    void Add(Handle handle, std::uint64_t begin, std::uint64_t end) {
        if (begin >= end) {
            return;
        }
        std::vector<Range>& ranges = buffers[FindOrInsert(handle)].ranges;
        if (ranges.empty() || begin > ranges.back().end) {
            ranges.push_back({begin, end});
            return;
        }
        // First range that ends at or after the new one begins: merge into it if they touch
        const typename std::vector<Range>::iterator it =
            std::ranges::lower_bound(ranges, begin, {}, &Range::end);
        if (it->begin > end) {
            ranges.insert(it, {begin, end});
            return;
        }
        it->begin = std::min(it->begin, begin);
        it->end = std::max(it->end, end);
        typename std::vector<Range>::iterator next = it + 1;
        while (next != ranges.end() && next->begin <= it->end) {
            it->end = std::max(it->end, next->end);
            ++next;
        }
        ranges.erase(it + 1, next);
    }

private:
    static constexpr std::uint32_t NONE = ~std::uint32_t{};
    static constexpr std::size_t INITIAL_SLOTS = 64;

    struct Range {
        std::uint64_t begin;
        std::uint64_t end;
    };

    struct Buffer {
        Handle handle{};
        /// Sorted, and never empty for a buffer in use. Two ranges never touch.
        std::vector<Range> ranges;
    };

    struct Slot {
        Handle handle{};
        std::uint32_t generation{};
        std::uint32_t index{};
    };

    [[nodiscard]] std::size_t FirstSlot(Handle handle) const noexcept {
        // Handles are often aligned addresses: keep the high bits of the product
        const std::uint64_t hash = std::bit_cast<std::uint64_t>(handle) * 0x9E3779B97F4A7C15ULL;
        return static_cast<std::size_t>(hash >> 32) & (slots.size() - 1);
    }

    [[nodiscard]] std::uint32_t Find(Handle handle) noexcept {
        if (last != NONE && buffers[last].handle == handle) {
            return last;
        }
        if (num_buffers == 0) {
            return NONE;
        }
        for (std::size_t slot = FirstSlot(handle);; slot = (slot + 1) & (slots.size() - 1)) {
            if (slots[slot].generation != generation) {
                return NONE;
            }
            if (slots[slot].handle == handle) {
                return last = slots[slot].index;
            }
        }
    }

    std::uint32_t FindOrInsert(Handle handle) {
        const std::uint32_t found = Find(handle);
        if (found != NONE) {
            return found;
        }
        if ((num_buffers + 1) * 2 > slots.size()) {
            Grow();
        }
        if (num_buffers == buffers.size()) {
            buffers.emplace_back();
        }
        const std::uint32_t index = static_cast<std::uint32_t>(num_buffers++);
        buffers[index].handle = handle;
        buffers[index].ranges.clear();
        Place(handle, index);
        return last = index;
    }

    void Place(Handle handle, std::uint32_t index) noexcept {
        std::size_t slot = FirstSlot(handle);
        while (slots[slot].generation == generation) {
            slot = (slot + 1) & (slots.size() - 1);
        }
        slots[slot] = {handle, generation, index};
    }

    void Grow() {
        slots.assign(std::max(INITIAL_SLOTS, slots.size() * 2), Slot{});
        for (std::size_t index = 0; index < num_buffers; ++index) {
            Place(buffers[index].handle, static_cast<std::uint32_t>(index));
        }
    }

    std::vector<Slot> slots;
    std::vector<Buffer> buffers;
    std::size_t num_buffers{};
    std::uint32_t generation{1};
    std::uint32_t last{NONE};
};

} // namespace VideoCommon
