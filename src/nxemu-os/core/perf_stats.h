// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <nxemu-module-spec/operating_system.h>
#include <cstdint>
#include "yuzu_common/frame_timing.h"

namespace Core {

/**
 * Class to manage and query performance/timing statistics. All public functions of this class are
 * thread-safe unless stated otherwise.
 */
class PerfStats {
public:
    using Clock = std::chrono::steady_clock;

    explicit PerfStats(PerformanceCaptureSharedState& capture_, uint64_t title_id_ = 0);
    ~PerfStats();
    void BeginSystemFrame();
    void EndSystemFrame();
    void EndGameFrame();
    void MeasureGameFrames(bool measure);
    void RestartGameFrames();
    uint32_t GameFrameTimes(float* times, uint32_t max_count);

    PerfStatsResults GetAndResetStats(std::chrono::microseconds current_system_time_us);

    /**
     * Returns the arithmetic mean of all frametime values stored in the performance history.
     */
    double GetMeanFrametime() const;

    /**
     * Gets the ratio between walltime and the emulated time of the previous system frame. This is
     * useful for scaling inputs or outputs moving between the two time domains.
     */
    double GetLastFrameTimeScale() const;

private:
    PerformanceCaptureSharedState& capture;
    const uint64_t title_id;
    mutable std::mutex object_mutex;

    /// Current index for writing to the perf_history array
    std::size_t current_index{0};
    /// Stores an hour of historical frametime data useful for processing and tracking performance
    /// regressions with code changes.
    std::array<double, 216000> perf_history{};

    /// Point when the cumulative counters were reset
    Clock::time_point reset_point = Clock::now();
    /// System time when the cumulative counters were reset
    std::chrono::microseconds reset_point_system_us{0};

    /// Cumulative duration (excluding v-sync/frame-limiting) of frames since last reset
    Clock::duration accumulated_frametime = Clock::duration::zero();
    /// Cumulative number of system frames (LCD VBlanks) presented since last reset
    uint32_t system_frames = 0;
    /// Cumulative number of game frames (GSP frame submissions) since last reset
    std::atomic<uint32_t> game_frames = 0;
    std::unique_ptr<Common::GameFrameTrace<>> frame_trace;
    std::atomic<bool> measure_game_frames = false;
    std::atomic<Clock::rep> last_game_frame = 0;
    std::atomic<Clock::rep> longest_game_frame = 0;
    std::array<std::atomic<float>, 1024> game_frame_times{};
    std::atomic<uint32_t> game_frame_times_written = 0;
    uint32_t game_frame_times_read = 0;

    /// Point when the previous system frame ended
    Clock::time_point previous_frame_end = reset_point;
    /// Point when the current system frame began
    Clock::time_point frame_begin = reset_point;
    /// Total visible duration (including frame-limiting, etc.) of the previous system frame
    Clock::duration previous_frame_length = Clock::duration::zero();
    /// Previously computed fps
    double previous_fps = 0;

    /// Process-memory sampling is intentionally low-frequency to keep capture overhead negligible.
    Clock::time_point next_process_memory_sample{};
};

class SpeedLimiter {
public:
    using Clock = std::chrono::steady_clock;

    void DoSpeedLimiting(std::chrono::microseconds current_system_time_us);

private:
    /// Emulated system time (in microseconds) at the last limiter invocation
    std::chrono::microseconds previous_system_time_us{0};
    /// Walltime at the last limiter invocation
    Clock::time_point previous_walltime = Clock::now();

    /// Accumulated difference between walltime and emulated time
    std::chrono::microseconds speed_limiting_delta_err{0};
};

} // namespace Core
