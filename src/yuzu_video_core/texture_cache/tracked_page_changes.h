// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "yuzu_video_core/address_types.h"

namespace VideoCommon {

struct TrackedPageChange {
    DAddr address;
    uint64_t size;
    int32_t delta; ///< 1 or -1

    bool operator==(const TrackedPageChange&) const = default;
};

/// What to add to and remove from the count of tracked pages when an image goes from the old ranges
/// to the new ones. The pages in both are left alone, so they never lose their protection. All that
/// is added comes first.
[[nodiscard]] inline std::vector<TrackedPageChange> TrackedPageChanges(
    std::span<const std::pair<DAddr, uint64_t>> old_ranges,
    std::span<const std::pair<DAddr, uint64_t>> new_ranges, uint64_t page_size) {
    // Both are in the order of the image, of which most of the time only a part changed
    const auto [first_old, first_new] = std::ranges::mismatch(old_ranges, new_ranges);
    old_ranges = {first_old, old_ranges.end()};
    new_ranges = {first_new, new_ranges.end()};
    const auto [last_old, last_new] =
        std::ranges::mismatch(old_ranges | std::views::reverse, new_ranges | std::views::reverse);
    old_ranges = {old_ranges.begin(), last_old.base()};
    new_ranges = {new_ranges.begin(), last_new.base()};
    const bool same_places = old_ranges.size() == new_ranges.size();
    std::vector<std::pair<DAddr, int32_t>> edges;
    const auto add_edges = [&](std::span<const std::pair<DAddr, uint64_t>> ranges,
                               std::span<const std::pair<DAddr, uint64_t>> others, int32_t delta) {
        for (size_t i = 0; i < ranges.size(); ++i) {
            const auto& [address, size] = ranges[i];
            if (same_places && ranges[i] == others[i]) {
                continue;
            }
            edges.emplace_back(Common::AlignDown(address, page_size), delta);
            edges.emplace_back(Common::AlignUp(address + size, page_size), -delta);
        }
    };
    add_edges(old_ranges, new_ranges, -1);
    add_edges(new_ranges, old_ranges, 1);
    std::ranges::sort(edges);

    std::vector<TrackedPageChange> changes;
    std::vector<TrackedPageChange> removed;
    int32_t count = 0;
    DAddr begin = 0;
    for (const std::pair<DAddr, int32_t>& edge : edges) {
        if (count != 0 && edge.first != begin) {
            const int32_t delta = count > 0 ? 1 : -1;
            // An image can hold the same memory more than once
            for (int32_t i = 0; i != count; i += delta) {
                (count > 0 ? changes : removed).push_back({begin, edge.first - begin, delta});
            }
        }
        begin = edge.first;
        count += edge.second;
    }
    changes.insert(changes.end(), removed.begin(), removed.end());
    return changes;
}

} // namespace VideoCommon
