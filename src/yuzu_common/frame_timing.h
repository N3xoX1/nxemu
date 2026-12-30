// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numeric>
#include <span>

namespace Common {

// The frame ring is filled from slot zero. Once full, order is irrelevant
// when selecting the slowest intervals. Keep only the largest 1% on stack.
template <size_t N>
std::array<double, 2> LowFrameRates(const std::array<float, N>& frames, size_t count) {
    if (!count) return {};
    std::array<float, std::max<size_t>(1, N / 100)> slowest;
    const size_t one = std::max<size_t>(1, count / 100);
    std::partial_sort_copy(frames.begin(), frames.begin() + count, slowest.begin(),
                           slowest.begin() + one, std::greater<float>{});
    const auto fps = [&](size_t n) {
        const double mean = std::accumulate(slowest.begin(), slowest.begin() + n, 0.0) / n;
        return mean > 0.0 ? 1000.0 / mean : 0.0;
    };
    return {fps(one), fps(std::max<size_t>(1, count / 1000))};
}

// Optional session capture. One renderer writes intervals, the control
// thread can reset the timestamp on pause. Read only after renderer shutdown.
// The bounded array is allocated once, with no logging on the frame path.
template <size_t Capacity = 216000>
class GameFrameTrace {
public:
    using Clock = std::chrono::steady_clock;

    void Record(Clock::time_point now) noexcept {
        if (count.load(std::memory_order_relaxed) >= Capacity) return;
        const Clock::rep stamp = now.time_since_epoch().count();
        const Clock::rep before = previous.exchange(stamp, std::memory_order_relaxed);
        if (before == Unset || stamp <= before) return;
        const size_t index = count.fetch_add(1, std::memory_order_relaxed);
        if (index >= Capacity) return;
        samples[index] = std::chrono::duration<double, std::milli>(
            Clock::duration{stamp - before}).count();
    }

    void Restart() noexcept { previous.store(Unset, std::memory_order_relaxed); }
    std::span<const double> Samples() const noexcept {
        return {samples.data(), std::min(Capacity, count.load(std::memory_order_relaxed))};
    }

private:
    static constexpr Clock::rep Unset = Clock::duration::min().count();
    std::atomic<Clock::rep> previous{Unset};
    std::atomic<size_t> count{};
    std::array<double, Capacity> samples{};
};

} // namespace Common
