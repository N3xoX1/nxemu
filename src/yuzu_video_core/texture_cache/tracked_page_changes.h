// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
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
    std::vector<std::pair<DAddr, int32_t>> edges;
    edges.reserve((old_ranges.size() + new_ranges.size()) * 2);
    const auto add_edges = [&](std::span<const std::pair<DAddr, uint64_t>> ranges, int32_t delta) {
        for (const std::pair<DAddr, uint64_t>& range : ranges) {
            edges.emplace_back(Common::AlignDown(range.first, page_size), delta);
            edges.emplace_back(Common::AlignUp(range.first + range.second, page_size), -delta);
        }
    };
    add_edges(old_ranges, -1);
    add_edges(new_ranges, 1);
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
