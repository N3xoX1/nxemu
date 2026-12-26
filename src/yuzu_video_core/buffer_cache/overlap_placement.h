// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon {

struct ByteRange {
    uint64_t offset{};
    uint64_t size{};
};

/// Computes the uncovered byte gaps in `[base_addr, base_addr + total_size)` given a list of
/// covered intervals `[begin, end)` (which need not be sorted and may touch or overlap).
/// Returned gaps are sorted ascending, non-empty, and expressed as offsets relative to `base_addr`.
inline boost::container::small_vector<ByteRange, 16> ComputeOverlapUncoveredGaps(
    DAddr base_addr, uint64_t total_size, std::span<const std::pair<DAddr, DAddr>> covered) {
    boost::container::small_vector<ByteRange, 16> gaps;
    if (total_size == 0) {
        return gaps;
    }
    const DAddr end_addr = base_addr + total_size;
    if (covered.empty()) {
        gaps.push_back(ByteRange{.offset = 0, .size = total_size});
        return gaps;
    }

    boost::container::small_vector<std::pair<DAddr, DAddr>, 16> sorted;
    sorted.reserve(covered.size());
    for (const std::pair<DAddr, DAddr>& range : covered) {
        if (range.second <= base_addr || range.first >= end_addr || range.first >= range.second) {
            continue;
        }
        sorted.emplace_back((std::max)(range.first, base_addr),
                            (std::min)(range.second, end_addr));
    }
    if (sorted.empty()) {
        gaps.push_back(ByteRange{.offset = 0, .size = total_size});
        return gaps;
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const std::pair<DAddr, DAddr>& lhs, const std::pair<DAddr, DAddr>& rhs) {
                  return lhs.first < rhs.first;
              });

    DAddr cursor = base_addr;
    for (const std::pair<DAddr, DAddr>& range : sorted) {
        if (range.first > cursor) {
            gaps.push_back(ByteRange{
                .offset = cursor - base_addr,
                .size = range.first - cursor,
            });
        }
        if (range.second > cursor) {
            cursor = range.second;
        }
    }
    if (cursor < end_addr) {
        gaps.push_back(ByteRange{
            .offset = cursor - base_addr,
            .size = end_addr - cursor,
        });
    }
    return gaps;
}

} // namespace VideoCommon
