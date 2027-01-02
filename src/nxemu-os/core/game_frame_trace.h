// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <span>

constexpr size_t OneHourOfFramesAt60Fps = 60 * 60 * 60;

template <size_t Capacity = OneHourOfFramesAt60Fps>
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
        samples[index] = std::chrono::duration<double, std::milli>(Clock::duration{stamp - before}).count();
    }

    void Restart() noexcept { previous.store(Unset, std::memory_order_relaxed); }

    // Only once the renderer has stopped, as Record writes the samples without a lock.
    std::span<const double> Samples() const noexcept {
        return {samples.data(), std::min(Capacity, count.load(std::memory_order_relaxed))};
    }

private:
    static constexpr Clock::rep Unset = Clock::duration::min().count();
    std::atomic<Clock::rep> previous{Unset};
    std::atomic<size_t> count{};
    std::array<double, Capacity> samples{};
};
