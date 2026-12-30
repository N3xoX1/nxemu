// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <numeric>
#include <thread>
#include <fmt/format.h>
#include "os_settings.h"
#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/path_util.h"
#include "core/perf_stats.h"
#include "core/performance_capture.h"

using namespace std::chrono_literals;
using DoubleSecs = std::chrono::duration<double, std::chrono::seconds::period>;
using std::chrono::duration_cast;
using std::chrono::microseconds;

// Purposefully ignore the first five frames, as there's a significant amount of overhead in
// booting that we shouldn't account for
constexpr std::size_t IgnoreFrames = 5;
#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
constexpr auto ProcessMemorySampleInterval = std::chrono::milliseconds{250};
#endif

namespace Core {

PerfStats::PerfStats(PerformanceCaptureSharedState& capture_, uint64_t title_id_)
    : capture(capture_), title_id(title_id_) {
    const char* trace = std::getenv("NXEMU_FRAME_TRACE");
    if (trace && trace[0] == '1') {
        frame_trace = std::make_unique<Common::GameFrameTrace<>>();
    }
}

PerfStats::~PerfStats() {
    if (frame_trace && !frame_trace->Samples().empty()) {
        const std::chrono::milliseconds::rep timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const std::filesystem::path path = Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) /
                          fmt::format("game-frames-{:016X}-{}.csv", title_id, timestamp);
        if (Common::FS::CreateParentDir(path)) {
            Common::FS::IOFile file(path, Common::FS::FileAccessMode::Write,
                                    Common::FS::FileType::TextFile);
            std::string csv{"GameFrameMs\n"};
            for (double ms : frame_trace->Samples()) {
                fmt::format_to(std::back_inserter(csv), "{:.6f}\n", ms);
            }
            void(file.WriteString(csv));
        }
    }

}

void PerfStats::BeginSystemFrame() {
    std::scoped_lock lock{object_mutex};

    frame_begin = Clock::now();
}

void PerfStats::EndSystemFrame() {
    std::scoped_lock lock{object_mutex};

    auto frame_end = Clock::now();
    const auto frame_time = frame_end - frame_begin;
    if (current_index < perf_history.size()) {
        perf_history[current_index++] =
            std::chrono::duration<double, std::milli>(frame_time).count();
    }
    accumulated_frametime += frame_time;
    system_frames += 1;

    previous_frame_length = frame_end - previous_frame_end;
    previous_frame_end = frame_end;
    PERF_CAPTURE_FRAME(capture, PerformanceFrameStream::Composite);
#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
    if (!capture.Epoch()) {
        next_process_memory_sample = frame_end + ProcessMemorySampleInterval;
    } else if (frame_end >= next_process_memory_sample) {
        next_process_memory_sample = frame_end + ProcessMemorySampleInterval;
        PerformanceCaptureProcessMemorySample sample{};
        if (QueryPerformanceCaptureProcessMemory(sample)) {
            PERF_CAPTURE_PROCESS_MEMORY(capture, sample.working_set_bytes, sample.private_bytes);
        }
    }
#endif
}

void PerfStats::EndGameFrame() {
    game_frames.fetch_add(1, std::memory_order_relaxed);
    PERF_CAPTURE_FRAME(capture, PerformanceFrameStream::GameFrame);
    const bool measure = measure_game_frames.load(std::memory_order_relaxed);
    if (!measure && !frame_trace) {
        return;
    }
    const Clock::time_point stamp = Clock::now();
    if (frame_trace) {
        frame_trace->Record(stamp);
    }
    if (!measure) {
        return;
    }
    const Clock::rep now = stamp.time_since_epoch().count();
    const Clock::rep previous = last_game_frame.exchange(now, std::memory_order_relaxed);
    if (previous == 0) {
        return;
    }
    const Clock::rep length = now - previous;
    const uint32_t index = game_frame_times_written.load(std::memory_order_relaxed);
    game_frame_times[index % game_frame_times.size()].store(
        std::chrono::duration<float, std::milli>(Clock::duration{length}).count(),
        std::memory_order_relaxed);
    game_frame_times_written.store(index + 1, std::memory_order_release);
    Clock::rep longest = longest_game_frame.load(std::memory_order_relaxed);
    while (length > longest &&
           !longest_game_frame.compare_exchange_weak(longest, length, std::memory_order_relaxed)) {
    }
}

void PerfStats::MeasureGameFrames(bool measure) {
    if (measure_game_frames.exchange(measure, std::memory_order_relaxed) != measure) {
        last_game_frame.store(0, std::memory_order_relaxed);
        longest_game_frame.store(0, std::memory_order_relaxed);
        std::scoped_lock lock{object_mutex};
        game_frame_times_read = game_frame_times_written.load(std::memory_order_relaxed);
    }
}

void PerfStats::RestartGameFrames() {
    if (frame_trace) frame_trace->Restart();
    last_game_frame.store(0, std::memory_order_relaxed);
}

uint32_t PerfStats::GameFrameTimes(float* times, uint32_t max_count) {
    std::scoped_lock lock{object_mutex};
    const uint32_t written = game_frame_times_written.load(std::memory_order_acquire);
    const uint32_t count = std::min({written - game_frame_times_read, max_count,
                                static_cast<uint32_t>(game_frame_times.size())});
    for (uint32_t i = 0; i < count; i++) {
        times[i] = game_frame_times[(written - count + i) % game_frame_times.size()].load(
            std::memory_order_relaxed);
    }
    game_frame_times_read = written;
    return count;
}

double PerfStats::GetMeanFrametime() const {
    std::scoped_lock lock{object_mutex};

    if (current_index <= IgnoreFrames) {
        return 0;
    }

    const double sum = std::accumulate(perf_history.begin() + IgnoreFrames,
                                       perf_history.begin() + current_index, 0.0);
    return sum / static_cast<double>(current_index - IgnoreFrames);
}

PerfStatsResults PerfStats::GetAndResetStats(microseconds current_system_time_us) {
    std::scoped_lock lock{object_mutex};

    const auto now = Clock::now();
    // Walltime elapsed since stats were reset
    const auto interval = duration_cast<DoubleSecs>(now - reset_point).count();

    const auto system_us_per_second = (current_system_time_us - reset_point_system_us) / interval;
    const double current_frames = static_cast<double>(game_frames.exchange(0, std::memory_order_relaxed));
    const auto current_fps = current_frames / interval;
    const Clock::rep last_frame = last_game_frame.load(std::memory_order_relaxed);
    const Clock::duration longest_frame{
        std::max(longest_game_frame.exchange(0, std::memory_order_relaxed),
                 last_frame != 0 ? now.time_since_epoch().count() - last_frame : Clock::rep{0})};
    const PerfStatsResults results{
        .system_fps = static_cast<double>(system_frames) / interval,
        .average_game_fps = (current_fps + previous_fps) / 2.0,
        .frametime = duration_cast<DoubleSecs>(accumulated_frametime).count() /
                     static_cast<double>(system_frames),
        .emulation_speed = system_us_per_second.count() / 1'000'000.0,
        .longest_game_frame = duration_cast<DoubleSecs>(longest_frame).count(),
    };

    // Temporary opt-in measurement alongside the NCE readback trace.
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    if (profile) {
        std::fprintf(stderr, "[NCE-FPS] interval=%.6f frames=%.0f fps=%.3f system_fps=%.3f longest_ms=%.3f at_s=%.6f\n",
                     interval, current_frames, current_fps, results.system_fps,
                     results.longest_game_frame * 1000.0, duration_cast<DoubleSecs>(now.time_since_epoch()).count());
    }

    // Reset counters
    reset_point = now;
    reset_point_system_us = current_system_time_us;
    accumulated_frametime = Clock::duration::zero();
    system_frames = 0;
    previous_fps = current_fps;

    return results;
}

double PerfStats::GetLastFrameTimeScale() const {
    std::scoped_lock lock{object_mutex};

    constexpr double FRAME_LENGTH = 1.0 / 60;
    return duration_cast<DoubleSecs>(previous_frame_length).count() / FRAME_LENGTH;
}

void SpeedLimiter::DoSpeedLimiting(microseconds current_system_time_us) {
    if (osSettings.use_multi_core ||
        !osSettings.use_speed_limit) {
        return;
    }

    auto now = Clock::now();

    const double sleep_scale = osSettings.speed_limit / 100.0;

    // Max lag caused by slow frames. Shouldn't be more than the length of a frame at the current
    // speed percent or it will clamp too much and prevent this from properly limiting to that
    // percent. High values means it'll take longer after a slow frame to recover and start
    // limiting
    const microseconds max_lag_time_us = duration_cast<microseconds>(
        std::chrono::duration<double, std::chrono::microseconds::period>(25ms / sleep_scale));
    speed_limiting_delta_err += duration_cast<microseconds>(
        std::chrono::duration<double, std::chrono::microseconds::period>(
            (current_system_time_us - previous_system_time_us) / sleep_scale));
    speed_limiting_delta_err -= duration_cast<microseconds>(now - previous_walltime);
    speed_limiting_delta_err =
        std::clamp(speed_limiting_delta_err, -max_lag_time_us, max_lag_time_us);

    if (speed_limiting_delta_err > microseconds::zero()) {
        std::this_thread::sleep_for(speed_limiting_delta_err);
        auto now_after_sleep = Clock::now();
        speed_limiting_delta_err -= duration_cast<microseconds>(now_after_sleep - now);
        now = now_after_sleep;
    }

    previous_system_time_us = current_system_time_us;
    previous_walltime = now;
}

} // namespace Core
