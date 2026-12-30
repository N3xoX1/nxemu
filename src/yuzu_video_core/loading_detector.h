// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstdint>

namespace VideoCommon {

/// Finds the moments when a game gives a lot of new memory to the GPU: it is loading, and a burst
/// of GPU work follows when it uses this memory for the first time.
class LoadingDetector {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr uint64_t LOADING_BYTES = 32ULL << 20;
    static constexpr Clock::duration WINDOW = std::chrono::seconds{1};
    static constexpr Clock::duration INTERVAL = std::chrono::milliseconds{250};

    /// `size` bytes were mapped at `now`. Returns true when the game is loading, at most once
    /// per INTERVAL.
    [[nodiscard]] bool OnMap(uint64_t size, Clock::time_point now) {
        if (now - window_start > WINDOW) {
            window_start = now;
            window_bytes = 0;
        }
        window_bytes += size;
        if (window_bytes < LOADING_BYTES || now - last_found < INTERVAL) {
            return false;
        }
        last_found = now;
        return true;
    }

private:
    Clock::time_point window_start{};
    Clock::time_point last_found{};
    uint64_t window_bytes = 0;
};

} // namespace VideoCommon
