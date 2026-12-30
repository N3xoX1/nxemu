// SPDX-License-Identifier: GPL-2.0-or-later
// Frame times of the performance overlay: measured for as long as the overlay asks for them.
#include "core/perf_stats.h"
#include "core/performance_capture.h"
#include "os_settings.h"

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <numeric>
#include <random>
#include <thread>
#include "yuzu_common/frame_timing.h"

OSSettings osSettings;

namespace {
void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "failed: %s\n", message);
        std::exit(1);
    }
}

void Present(Core::PerfStats& stats, unsigned frames) {
    for (unsigned i = 0; i < frames; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        stats.EndGameFrame();
    }
}
} // namespace

int main() {
    static PerformanceCaptureSharedState capture;
    static Core::PerfStats stats{capture}; // an hour of frame times, too large for the stack
    float times[1024];

    Present(stats, 3);
    Check(stats.GameFrameTimes(times, 1024) == 0, "times recorded while nothing measures");

    // The overlay asks again at every refresh, which must not restart the measure.
    stats.MeasureGameFrames(true);
    stats.GetAndResetStats(std::chrono::microseconds{0});
    for (unsigned refresh = 1; refresh <= 3; ++refresh) {
        Present(stats, 5);
        stats.MeasureGameFrames(true);
        const PerfStatsResults results = stats.GetAndResetStats(std::chrono::microseconds{refresh * 1000});
        // The first frame has no previous one to be timed from.
        const std::uint32_t expected = refresh == 1 ? 4 : 5;
        Check(stats.GameFrameTimes(times, 1024) == expected, "number of frame times");
        for (std::uint32_t i = 0; i < expected; ++i) {
            Check(times[i] > 0.0f, "frame time");
        }
        Check(results.longest_game_frame > 0.0, "longest frame");
        Check(results.average_game_fps > 0.0, "game fps");
    }

    stats.MeasureGameFrames(false);
    Present(stats, 3);
    Check(stats.GameFrameTimes(times, 1024) == 0, "times recorded after the overlay closed");

    // Verify GameFrameTrace and LowFrameRates (O(N) overlay low-FPS calculation).
    {
        using namespace std::chrono_literals;
        Common::GameFrameTrace<3> trace;
        const Common::GameFrameTrace<3>::Clock::time_point start = decltype(trace)::Clock::time_point{};
        trace.Record(start);
        trace.Record(start + 16ms);
        trace.Restart();
        trace.Record(start + 6s);
        trace.Record(start + 6033ms);
        trace.Record(start + 6113ms);
        trace.Record(start + 6153ms);
        const std::span<const double> timings = trace.Samples();
        Check(timings.size() == 3 && timings[0] == 16 && timings[1] == 33 && timings[2] == 80,
              "first frame, pause, clock conversion and capture limit");

        std::array<float, 1000> frames{};
        std::mt19937 rng{2026};
        for (float& ms : frames) ms = (1 + rng() % 600) / 10.0f;
        Check(Common::LowFrameRates(frames, 0) == std::array<double, 2>{}, "empty ring");
        for (size_t count = 1; count <= frames.size(); ++count) {
            std::array<float, 1000> sorted = frames;
            std::sort(sorted.begin(), sorted.begin() + count, std::greater<float>{});
            const auto expected = [&](size_t share) {
                const size_t n = std::max<size_t>(1, count / share);
                return 1000.0 / (std::accumulate(sorted.begin(), sorted.begin() + n, 0.0) / n);
            };
            const auto [low, rare] = Common::LowFrameRates(frames, count);
            Check(low == expected(100) && rare == expected(1000), "overlay and sorted samples");
        }
    }
    std::puts("Perf stats: pass");
}
