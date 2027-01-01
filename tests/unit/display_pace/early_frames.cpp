// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <vector>

#include "nxemu-module-spec/video.h"
#include "nxemu-os/core/frame_lead.h"
#include "yuzu_video_core/display_pace.h"

// FrameLead decides when the frames are shown, DisplayPace how long the emulated refresh lasts.
// Each one changes what the other sees, so this plays both together in front of a display.

using VideoCore::DisplayPace;

namespace {

int failures = 0;

void Check(bool condition, const char* what, double hz, int interval, double latency,
           double value) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s: %.2f Hz, %d fps, latency %.1f ms (%g)\n", what, hz,
                     60 / interval, latency, value);
        ++failures;
    }
}

/// All the times are in ms
struct Setup {
    double hz = 59.95;
    int interval = 1;     ///< Emulated refreshes for each frame of the game
    double latency = 0.0; ///< What the compositor takes after the refresh that takes the frame
    double game = 1.0;    ///< When the frame is ready after the emulated refresh
    double game_noise = 0.3;
    double gpu = 3.0; ///< What the host GPU takes after that
    double gpu_noise = 0.5;
    double wake_noise = 0.0; ///< How late the threads that measure wake up
    double slow_game = 0.0;  ///< One frame each `slow_every` seconds takes that much longer
    double slow_gpu = 0.0;
    double slow_every = 5.0;
    /// The host GPU has nothing to do for 3 seconds, then `gpu` for 3 seconds, and `slow_gpu` more
    /// for the last 4 frames of them
    bool gpu_swings = false;
    /// Once a minute the display shows only every other refresh, for 6 pictures
    bool half_rate = false;
    /// The host GPU works on a frame as soon as the game is done with it, not once it is shown
    bool gpu_ahead = false;
    bool rate_known = true;
    InputLagMode mode = InputLagMode::Minimal;
    int seconds = 200;
};

struct Result {
    int uneven = 0;       ///< Pictures that did not stay as long as they should, after 20 seconds
    double latency = 0.0; ///< From the finished frame to its picture, for 95 % of them
    int32_t stretch = 0;
};

Result Play(const Setup& setup) {
    // The frame has to be there that much before the refresh of the display
    constexpr double DEADLINE = 1.5;
    constexpr std::size_t IMAGES = 3;
    const auto at = [](double ms) {
        return DisplayPace::Clock::time_point{
            std::chrono::duration_cast<DisplayPace::Clock::duration>(
                std::chrono::duration<double, std::milli>(ms))};
    };
    const auto ns = [](double ms) { return static_cast<int64_t>(ms * 1e6); };
    uint32_t seed = 1;
    const auto random = [&seed] {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 16) / 65536.0;
    };
    struct Frame {
        double given, ready, shown;
    };

    DisplayPace pace;
    if (setup.rate_known) {
        pace.SetDisplayRate(static_cast<float>(setup.hz));
    }
    pace.KeepOneMore(setup.mode == InputLagMode::Normal);
    Core::FrameLead lead;
    Result result;
    std::deque<Frame> on_the_way;
    std::deque<double> images;
    std::vector<double> latencies;
    const double refresh = 1000.0 / setup.hz;
    const double per_picture = setup.interval * std::round(setup.hz / 60.0);
    const int slow_frames = static_cast<int>(setup.slow_every * 60) / setup.interval;
    double now = 1000.0;
    double last_ready = 0.0;
    double last_refresh = 0.0;
    int half_rate_since = 0;
    for (int n = 1; now < 1000.0 * (setup.seconds + 1); ++n) {
        while (!on_the_way.empty() && on_the_way.front().shown <= now) {
            const Frame& frame = on_the_way.front();
            const double shown = frame.shown + random() * setup.wake_noise;
            const double ready = frame.ready + random() * setup.wake_noise;
            pace.Shown(at(frame.given), at(shown), at(std::min(ready, shown)));
            on_the_way.pop_front();
        }
        const double period = setup.interval * (1000.0 / 60.0) * (1.0 + pace.StretchPpm() / 1e6);
        const int64_t reserve = setup.mode == InputLagMode::Balanced
                                    ? Core::FrameLead::ONE_PICTURE_NS
                                    : Core::FrameLead::LeastReserve(ns(period));
        const std::optional<Core::FrameLead::EarlyFrame> early =
            setup.mode == InputLagMode::Normal
                ? std::nullopt
                : lead.OnRefresh(ns(now), ns(period), 1, n, pace.IsPaced(), reserve);
        const bool slow = n % slow_frames == 0;
        const double queued =
            setup.game + random() * setup.game_noise + (slow ? setup.slow_game : 0.0);
        lead.OnFrameReady(ns(now + queued), 1, n + 1);
        double given = early ? now + std::max(early->delay / 1e6, queued) : now + period + 0.1;
        while (images.size() >= IMAGES) {
            given = std::max(given, images.front());
            images.pop_front();
        }
        double gpu = setup.gpu + (slow ? setup.slow_gpu : 0.0);
        if (setup.gpu_swings) {
            const int part = n % (360 / setup.interval);
            const int busy = part - 180 / setup.interval;
            gpu = busy < 0 ? 0.0
                           : setup.gpu + (busy >= 180 / setup.interval - 4 ? setup.slow_gpu : 0.0);
        }
        gpu += random() * setup.gpu_noise;
        const double ready = std::max(
            setup.gpu_ahead ? std::max(given, now + queued + gpu) : given + gpu, last_ready);
        last_ready = ready;
        const int since_half_rate = n * setup.interval % 3600 - 1800;
        const bool skips =
            setup.half_rate && since_half_rate >= 0 && since_half_rate < 6 * setup.interval;
        const double taken =
            std::max(std::ceil((ready + DEADLINE) / refresh),
                     last_refresh + (skips ? 2.0 : 1.0) * (skips ? setup.interval : 1));
        images.push_back(taken * refresh);
        if (now > 21'000.0) {
            result.uneven += taken - last_refresh != per_picture;
            half_rate_since = skips ? 0 : half_rate_since + setup.interval;
            // The frames that piled up then take up to 20 seconds to catch up with
            if (!setup.half_rate || half_rate_since > 25 * 60) {
                latencies.push_back(taken * refresh + setup.latency - now - queued);
            }
        }
        last_refresh = taken;
        on_the_way.push_back({given, ready, taken * refresh + setup.latency});
        now += period;
    }
    const std::vector<double>::iterator place = latencies.begin() + latencies.size() * 95 / 100;
    std::nth_element(latencies.begin(), place, latencies.end());
    result.latency = *place;
    result.stretch = pace.StretchPpm();
    return result;
}

} // namespace

int main() {
    constexpr double LATENCIES[] = {0.0, 2.0, 4.0, 5.0, 6.0, 8.0, 12.0, 14.0, 16.7, 25.0, 33.3};
    const auto check = [&](const char* what, Setup setup, int most_uneven, double most_latency) {
        for (const double latency : LATENCIES) {
            setup.latency = latency;
            const Result r = Play(setup);
            Check(r.uneven <= most_uneven, what, setup.hz, setup.interval, latency, r.uneven);
            // The frames do not pile up behind a slow compositor either
            Check(r.latency < latency + most_latency, what, setup.hz, setup.interval, latency,
                  r.latency);
        }
    };
    for (const int interval : {1, 2}) {
        // What the compositor takes is found once, by missing a refresh, and remembered
        for (const double hz : {59.94, 59.95, 60.0, 60.02}) {
            for (const double gpu : {1.0, 3.0, 8.0}) {
                check("a compositor that takes long", {.hz = hz, .interval = interval, .gpu = gpu},
                      interval == 1 ? 3 : 6, gpu + (interval == 1 ? 17.0 : 21.0));
            }
        }
        check("threads that wake up late", {.interval = interval, .wake_noise = 0.5}, 8, 23.0);
        check("irregular frames", {.interval = interval, .game_noise = 3.0, .gpu_noise = 4.0}, 8,
              26.0);

        // There are 36 slow frames: only the first ones may be seen, the next ones have room
        check("a slow frame of the game", {.interval = interval, .slow_game = 6.0}, 8, 24.0);
        check("a slower frame of the game", {.interval = interval, .slow_game = 10.0}, 12, 26.0);
        check("a slow frame of the host GPU", {.interval = interval, .slow_gpu = 6.0}, 8, 24.0);
        check("a slower frame of the host GPU", {.interval = interval, .slow_gpu = 10.0}, 12, 26.0);

        // The frames kept early enough for the slow ones may not reach the refresh before when the
        // host GPU gets fast again
        check("a load of the host GPU that comes and goes",
              {.interval = interval, .gpu = 4.0, .slow_gpu = 6.0, .gpu_swings = true}, 8, 26.0);
        check("a load of the host GPU that comes and goes, irregular frames",
              {.interval = interval,
               .game_noise = 2.0,
               .gpu = 4.0,
               .slow_gpu = 6.0,
               .gpu_swings = true},
              12, 26.0);

        // A display that skips refreshes says nothing about how long it takes
        check("a display that stops now and then", {.interval = interval, .half_rate = true},
              interval == 1 ? 25 : 60, 22.0);

        // On a faster display the frames hardly wait: nothing is to be followed
        for (const double hz : {120.0, 240.0}) {
            for (const double latency : LATENCIES) {
                const Result r = Play({.hz = hz, .interval = interval, .latency = latency});
                Check(r.uneven == 0, "a faster display", hz, interval, latency, r.uneven);
                Check(r.stretch == 0, "keeps the speed", hz, interval, latency, r.stretch);
                // Without its rate it takes a few pictures to find out. They leave the frames in
                // any phase, and one that is ready just as the display takes it is irregular: that
                // is not so in the other phase.
                int uneven = 1 << 30;
                for (const double game : {1.0, 1.7}) {
                    const Result unknown = Play({.hz = hz,
                                                 .interval = interval,
                                                 .latency = latency,
                                                 .game = game,
                                                 .rate_known = false});
                    Check(std::abs(unknown.stretch) <= 5, "keeps the speed, unknown rate", hz,
                          interval, latency, unknown.stretch);
                    uneven = std::min(uneven, unknown.uneven);
                }
                Check(uneven <= 50, "a faster display of unknown rate", hz, interval, latency,
                      uneven);
            }
        }
    }
    // One each 45 seconds: a frame that was seen late is remembered for longer than the others
    for (const int interval : {1, 2}) {
        for (const double slow : {6.0, 10.0}) {
            check("a rare slow frame of the game",
                  {.interval = interval, .slow_game = slow, .slow_every = 45.0, .seconds = 1000},
                  slow < 8.0 ? 10 : 16, 26.0);
            check("a rare slow frame of the host GPU",
                  {.interval = interval, .slow_gpu = slow, .slow_every = 45.0, .seconds = 1000},
                  slow < 8.0 ? 10 : 16, 26.0);
        }
    }
    // With a picture kept ready, even the frames that are far too late are not seen, each time
    // for one more refresh of lag at most
    for (const int interval : {1, 2}) {
        const auto keep = [&](const char* what, InputLagMode mode, Setup setup, double latency) {
            setup.interval = interval;
            setup.mode = mode;
            check(what, setup, interval == 1 ? 4 : 6, latency);
        };
        keep("balanced: regular frames", InputLagMode::Balanced, {}, 38.0);
        keep("balanced: very slow frames of the game", InputLagMode::Balanced, {.slow_game = 14.0},
             40.0);
        keep("normal: regular frames", InputLagMode::Normal, {}, 54.0);
        keep("normal: very slow frames of the game", InputLagMode::Normal, {.slow_game = 14.0},
             54.0);
    }
    // Heavy frames now and then: at 30 fps only the first ones may be seen
    check("a heavy frame of the host GPU at 30 fps",
          {.interval = 2,
           .gpu = 0.5,
           .slow_gpu = 14.0,
           .slow_every = 45.0,
           .gpu_ahead = true,
           .seconds = 1000},
          12, 26.0);
    // A game at 30 fps has room for a slow frame of nearly a whole refresh
    check("a much slower frame at 30 fps", {.interval = 2, .slow_game = 14.0}, 12, 30.0);
    if (failures == 0) {
        std::puts("early_frames: all checks passed");
    }
    return failures != 0;
}
