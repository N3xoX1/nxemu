// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <numeric>

// A ring that has not wrapped yet holds its frames in the first count slots.
template <size_t N>
std::array<double, 2> LowFrameRates(const std::array<float, N> & frames, size_t count)
{
    if (count == 0)
    {
        return {};
    }
    std::array<float, std::max<size_t>(1, N / 100)> slowest;
    const size_t slowestPercent = std::max<size_t>(1, count / 100);
    const size_t slowestTenthPercent = std::max<size_t>(1, count / 1000);
    std::partial_sort_copy(frames.begin(), frames.begin() + count, slowest.begin(), slowest.begin() + slowestPercent, std::greater<float>{});
    const auto averageFps = [&](size_t slowestCount) {
        const double meanMs = std::accumulate(slowest.begin(), slowest.begin() + slowestCount, 0.0) / slowestCount;
        return meanMs > 0.0 ? 1000.0 / meanMs : 0.0;
    };
    return {averageFps(slowestPercent), averageFps(slowestTenthPercent)};
}
