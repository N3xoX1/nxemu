// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace VideoCore {

/// Keeps the emulated display from running ahead of a host display that is slightly slower than
/// 60 Hz, as most are (59.94 or 59.95 Hz). Without it the frames pile up in front of the display
/// until none is free: every frame is shown several refreshes late, and one is lost each time the
/// difference makes a whole frame. The longer a frame waits behind the one before it, the longer
/// the emulated refresh gets. It settles near the middle of a refresh, where a frame that comes
/// a little early or late is still shown in its turn.
///
/// The GPU and the compositor also hold every frame back. No pace can take that time away, so it
/// must not count as a wait: following it would leave the display without a frame.
class DisplayPace {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::nanoseconds REFRESH{1'000'000'000 / 60};
    /// 0.5 %: too little to hear or see. A display slower than that keeps the old behavior.
    static constexpr uint32_t MAX_STRETCH_PPM = 5000;
    /// The part of a refresh that a frame may wait behind the one before it for free
    static constexpr double FREE_WAIT = 0.25;
    /// For each refresh past that. A 59.95 Hz display needs 834, a 59.94 Hz one 1001.
    static constexpr double PPM_PER_REFRESH = 4000.0;

    /// One thread: a frame of the game was given to the display, then shown
    void Shown(Clock::time_point given, Clock::time_point shown) {
        UpdateDelay(given, shown);
        const Clock::duration behind = std::max(last_shown - given - delay, Clock::duration{});
        last_shown = shown;
        last_given = given;
        const double refreshes = std::min(std::chrono::duration<double>(behind) / REFRESH, 8.0);
        average += (refreshes - average) / 16.0;
        const double ppm = (average - FREE_WAIT) * PPM_PER_REFRESH;
        stretch.store(static_cast<uint32_t>(std::clamp(ppm, 0.0, double{MAX_STRETCH_PPM})),
                      std::memory_order_relaxed);
    }

    /// The same thread: nothing tells when this frame was shown
    void Lost() {
        last_shown = {};
        last_given = {};
        delay = {};
        least_delay = {};
        average = 0.0;
        Stop();
    }

    /// Any thread: the display no longer makes the frames wait for its refresh
    void Stop() {
        stretch.store(0, std::memory_order_relaxed);
    }

    /// Any thread: how much longer the emulated refresh must last, in parts per million
    [[nodiscard]] uint32_t StretchPpm() const {
        return stretch.load(std::memory_order_relaxed);
    }

private:
    /// A frame that waits for no other is shown at the first refresh once it is ready, so no
    /// frame has more delay than its whole time less one refresh.
    void UpdateDelay(Clock::time_point given, Clock::time_point shown) {
        const Clock::duration most = std::max(
            shown - given - std::chrono::duration_cast<Clock::duration>(REFRESH), Clock::duration{});
        least_delay = std::min(least_delay, most);
        // One refresh went by without a frame although the game was on time. When no frame came
        // through faster since the last time, it is the pace that took away what was no wait.
        const Clock::duration gap = shown - last_shown;
        if (stretch.load(std::memory_order_relaxed) != 0 &&
            given - last_given < REFRESH * 3 / 2 && gap > REFRESH * 3 / 2 &&
            gap < REFRESH * 5 / 2) {
            delay = std::max(delay, least_delay);
            least_delay = most;
        }
        delay = std::min(delay, most);
    }

    Clock::time_point last_shown{};
    Clock::time_point last_given{};
    /// How long a frame takes to be ready for the display, as far as known
    Clock::duration delay{};
    /// The most it can be, from the frames since the display was last left without one
    Clock::duration least_delay{};
    double average{};
    std::atomic<uint32_t> stretch{};
};
inline DisplayPace display_pace;

} // namespace VideoCore
