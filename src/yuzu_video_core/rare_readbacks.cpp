// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/rare_readbacks.h"

#include <array>
#include <atomic>
#include <cstdlib>

#include "yuzu_common/logging/log.h"

namespace VideoCommon::RareReadbacks {
namespace {

constexpr u64 PAGE_BITS = 12;
constexpr u64 TIME_BITS = 24;
constexpr u64 TIME_MASK = (u64{1} << TIME_BITS) - 1;
constexpr u64 TAG_MASK = (u64{1} << (64 - TIME_BITS)) - 1;
constexpr unsigned PAGE_INDEX_BITS = 16;
constexpr unsigned BATCH_INDEX_BITS = 10;

// A download is rare when its page was not downloaded in this many previous frames. Games read
// readbacks through rings of three or four buffers, each downloaded every few frames.
u64 ReadWindow() noexcept {
    const char* value = std::getenv("NXEMU_RARE_READBACK_FRAMES");
    return value != nullptr ? std::strtoull(value, nullptr, 10) : u64{8};
}

const u64 window = ReadWindow();
// A batch repeated within this many frames is not rare and skips the page table. Its pages are
// refreshed at least this often, so they stay inside the window for other batches.
const u64 refresh = window / 2 > 0 ? window / 2 : 1;

// Entries hold a tag in the high bits and the frame in the low TIME_BITS. Frames start at 1 so
// that an empty entry never matches. TOTK downloads thousands of pages per frame: a small page
// table makes them evict each other and look rare.
std::atomic<u64> frame{1};
std::atomic<u64> rare_count{0};
std::array<std::atomic<u64>, size_t{1} << PAGE_INDEX_BITS> pages{};
std::array<std::atomic<u64>, size_t{1} << BATCH_INDEX_BITS> batches{};

// True when the tag was stored within max_age frames. Stores it with the current frame either way.
bool SeenWithin(std::atomic<u64>& entry, u64 tag, u64 now, u64 max_age) noexcept {
    const u64 previous = entry.load(std::memory_order_relaxed);
    const bool seen = previous != 0 && (previous >> TIME_BITS) == tag &&
                      ((now - previous) & TIME_MASK) <= max_age;
    entry.store((tag << TIME_BITS) | (now & TIME_MASK), std::memory_order_relaxed);
    return seen;
}

u64 BatchHash(std::span<const std::pair<DAddr, u64>> ranges) noexcept {
    u64 hash = ranges.size();
    for (const auto& [addr, size] : ranges) {
        hash = ((hash ^ addr) * 0x9E3779B97F4A7C15ULL) + size;
    }
    hash ^= hash >> 29;
    return hash * 0xBF58476D1CE4E5B9ULL;
}

} // namespace

LTO_NOINLINE u64 CollectRare(std::span<const std::pair<DAddr, u64>> ranges, Ranges& rare) noexcept {
    if (window == 0 || ranges.empty()) {
        return 0;
    }
    const u64 now = frame.load(std::memory_order_relaxed);
    const u64 hash = BatchHash(ranges);
    std::atomic<u64>& batch = batches[hash >> (64 - BATCH_INDEX_BITS)];
    const u64 batch_tag = hash & TAG_MASK;
    const u64 previous = batch.load(std::memory_order_relaxed);
    if (previous != 0 && (previous >> TIME_BITS) == batch_tag &&
        ((now - previous) & TIME_MASK) < refresh) {
        return 0;
    }
    batch.store((batch_tag << TIME_BITS) | (now & TIME_MASK), std::memory_order_relaxed);

    // A range that grew since its last copy is rare through its new pages, so none is skipped.
    // Checking a page costs far less than copying it back.
    u64 rare_bytes = 0;
    u64 rare_page = 0;
    for (const auto& [addr, size] : ranges) {
        const u64 first = addr >> PAGE_BITS;
        const u64 last = (addr + (size == 0 ? 0 : size - 1)) >> PAGE_BITS;
        bool range_rare = false;
        for (u64 page = first; page <= last; ++page) {
            const u64 tag = page & TAG_MASK;
            const size_t index =
                static_cast<size_t>((tag * 0x9E3779B97F4A7C15ULL) >> (64 - PAGE_INDEX_BITS));
            if (!SeenWithin(pages[index], tag, now, window) && !range_rare) {
                range_rare = true;
                if (rare_bytes == 0) {
                    rare_page = page << PAGE_BITS;
                }
            }
        }
        if (range_rare) {
            rare.emplace_back(addr, size);
            rare_bytes += size;
        }
    }
    if (rare_bytes != 0) {
        const u64 count = rare_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 64 || (count & 1023) == 0) {
            LOG_DEBUG(HW_GPU,
                      "Read protects a rare readback: new page {:#x}, {} of {} ranges, {} bytes "
                      "({} so far)",
                      rare_page, rare.size(), ranges.size(), rare_bytes, count);
        }
    }
    return rare_bytes;
}

LTO_NOINLINE void TickFrame() noexcept {
    frame.fetch_add(1, std::memory_order_relaxed);
}

} // namespace VideoCommon::RareReadbacks
