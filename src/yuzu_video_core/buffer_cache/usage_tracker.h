// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "yuzu_video_core/ir/buffer_access.h"
#include <cstdint>

namespace VideoCommon {

class UsageTracker {
    static constexpr size_t BYTES_PER_BIT_SHIFT = 6;
    static constexpr size_t PAGE_SHIFT = 6 + BYTES_PER_BIT_SHIFT;
    static constexpr size_t PAGE_BYTES = 1 << PAGE_SHIFT;

public:
    explicit UsageTracker(size_t size) {
        const size_t num_pages = (size >> PAGE_SHIFT) + 1;
        pages.resize(num_pages, 0ULL);
    }

    void Reset() noexcept {
        if (!tracked) {
            return;
        }
        tracked = false;
        std::ranges::fill(pages, 0ULL);
        covered_begin = covered_end = 0;
    }

    void Track(uint64_t offset, uint64_t size) noexcept {
        if (size == 0) {
            return;
        }
        const size_t page = offset >> PAGE_SHIFT;
        const size_t page_end = (offset + size) >> PAGE_SHIFT;
        if (page_end < page || page_end >= pages.size()) {
            return;
        }
        // Usage only grows until Reset. Rebinding a large texel buffer must not fill
        // its bitmap on every draw when these blocks are already known to be used.
        const uint64_t begin_block = offset >> BYTES_PER_BIT_SHIFT;
        const uint64_t end_block = ((offset + size - 1) >> BYTES_PER_BIT_SHIFT) + 1;
        if (covered_begin <= begin_block && end_block <= covered_end) {
            return;
        }
        if (begin_block <= covered_end && covered_begin <= end_block) {
            covered_begin = std::min(covered_begin, begin_block);
            covered_end = std::max(covered_end, end_block);
        } else if (end_block - begin_block > covered_end - covered_begin) {
            // Keep the largest covered interval when disjoint small bindings alternate.
            covered_begin = begin_block;
            covered_end = end_block;
        }
        tracked = true;
        TrackPage(page, offset, size);
        if (page == page_end) {
            return;
        }
        if (page + 1 < page_end) {
            std::memset(&pages[page + 1], 0xFF, (page_end - page - 1) * sizeof(uint64_t));
        }
        const size_t offset_end = offset + size;
        const size_t offset_end_page_aligned = Common::AlignDown(offset_end, PAGE_BYTES);
        TrackPage(page_end, offset_end_page_aligned, offset_end - offset_end_page_aligned);
    }

    [[nodiscard]] bool IsUsed(uint64_t offset, uint64_t size) const noexcept {
        if (size == 0) {
            return false;
        }
        const size_t page = offset >> PAGE_SHIFT;
        const size_t page_end = (offset + size) >> PAGE_SHIFT;
        if (page_end < page || page_end >= pages.size()) {
            return false;
        }
        if (IsPageUsed(page, offset, size)) {
            return true;
        }
        if (page == page_end) {
            return false;
        }
        for (size_t i = page + 1; i < page_end; i++) {
            if (pages[i] != 0) {
                return true;
            }
        }
        const size_t offset_end = offset + size;
        const size_t offset_end_page_aligned = Common::AlignDown(offset_end, PAGE_BYTES);
        return IsPageUsed(page_end, offset_end_page_aligned, offset_end - offset_end_page_aligned);
    }

private:
    static uint64_t PageMask(uint64_t offset, uint64_t size) noexcept {
        if (size == 0) {
            return 0;
        }
        const size_t offset_in_page = offset % PAGE_BYTES;
        const size_t first_bit = offset_in_page >> BYTES_PER_BIT_SHIFT;
        const size_t end_offset = std::min<uint64_t>(offset_in_page + size, PAGE_BYTES);
        const size_t end_bit =
            Common::AlignUp(end_offset, size_t{1} << BYTES_PER_BIT_SHIFT) >> BYTES_PER_BIT_SHIFT;
        // Every touched 64-byte block is used, including unaligned and sub-block writes.
        return (~uint64_t{0} << first_bit) & (~uint64_t{0} >> (64 - end_bit));
    }

    void TrackPage(uint64_t page, uint64_t offset, uint64_t size) noexcept {
        pages[page] |= PageMask(offset, size);
    }

    bool IsPageUsed(uint64_t page, uint64_t offset, uint64_t size) const noexcept {
        return (pages[page] & PageMask(offset, size)) != 0;
    }

private:
    std::vector<uint64_t> pages;
    uint64_t covered_begin{};
    uint64_t covered_end{};
    bool tracked{};
};

/// Whether an upload can run ahead of the commands recorded so far: none of them uses what it writes.
template <typename Buffer>
[[nodiscard]] bool CanMoveUploadAhead(const Buffer& buffer,
                                      std::span<const IR::BufferCopy> copies) noexcept {
    return std::ranges::all_of(copies, [&buffer](const IR::BufferCopy& copy) {
        const IR::BufferAccess destination = copy.Destination();
        return destination.Fits(buffer.SizeBytes()) &&
               !buffer.IsRegionUsed(destination.offset, destination.size);
    });
}

} // namespace VideoCommon
