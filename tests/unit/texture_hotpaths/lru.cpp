// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/lru_cache.h"

#include <array>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
struct Traits {
    using ObjectType = size_t;
    using TickType = uint64_t;
};
using Cache = Common::LeastRecentlyUsedCache<Traits, 2>;

void Check(bool ok) {
    if (!ok) {
        throw std::runtime_error("LRU scan order mismatch");
    }
}

void TestLongPrefix() {
    Cache cache;
    constexpr size_t pinned = 1024;
    constexpr size_t budget = 128;
    constexpr size_t victims = 10;
    std::array<size_t, pinned + victims> ids{};
    for (size_t i = 0; i < ids.size(); ++i) {
        ids[i] = cache.Insert(i, 1);
    }
    cache.Insert(ids.size(), 90);
    size_t reclaimed = 0;
    for (size_t frame = 0; frame < 9; ++frame) {
        size_t visits = 0;
        cache.ScanBelow<0>(50, [&](size_t i) {
            if (visits == budget) return true;
            Check(i == frame * budget + visits++);
            if (i >= pinned) {
                cache.Free(ids[i]);
                ++reclaimed;
            }
            return false;
        });
        Check(visits == (frame == 8 ? victims : budget));
    }
    Check(reclaimed == victims);
    std::printf("Pinned prefix %zu, visits/frame <= %zu, reclaimed %zu on frame 9\n",
                pinned, budget, reclaimed);
}

void TestChangesBetweenPasses() {
    Cache cache;
    std::array<size_t, 6> ids{};
    for (size_t i = 0; i < ids.size(); ++i) ids[i] = cache.Insert(i, i);
    const auto scan = [&]<size_t Pass>(uint64_t threshold, size_t limit) {
        std::vector<size_t> seen;
        cache.ScanBelow<Pass>(threshold, [&](size_t i) {
            if (seen.size() == limit) return true;
            seen.push_back(i);
            return false;
        });
        return seen;
    };
    using List = std::vector<size_t>;
    Check(scan.operator()<0>(5, 2) == List{0, 1});
    Check(scan.operator()<1>(5, 3) == List{0, 1, 2});
    cache.Touch(ids[2], 10);
    cache.Free(ids[3]);
    Check(cache.Insert(9, 11) == ids[3]);
    Check(scan.operator()<0>(5, 1) == List{4});
    Check(scan.operator()<1>(5, 8) == List{4, 5});
    // A lower age cutoff can make the saved cursor too recent.
    Check(scan.operator()<0>(1, 8) == List{0, 1});
    Check(scan.operator()<1>(11, 5) == List{0, 1, 4, 5, 2});
    cache.Free(ids[3]); // cursor was at the tail
    Check(scan.operator()<1>(11, 8) == List{0, 1, 4, 5, 2});
    size_t visits = 0;
    cache.ForEachItemBelow(0, [&](size_t i) { Check(i == 0); ++visits; });
    Check(visits == 1);
}
} // namespace

int main() {
    TestLongPrefix();
    TestChangesBetweenPasses();
}
