// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>

#include "yuzu_video_core/display_pace.h"

using VideoCore::DisplayPace;
using namespace std::chrono_literals;

namespace {

int failures = 0;

void Check(bool condition, const char* what, double value) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s (%g)\n", what, value);
        ++failures;
    }
}

struct Result {
    int lost{};           ///< Frames with no free image in front of the display
    int repeated{};       ///< Refreshes without a new frame, after the first second
    double most_behind{}; ///< In refreshes, in the second half
    int32_t stretch{};
    int32_t most_stretch{};
    double wait{};        ///< In refreshes behind the frame before, the mean of the last 10 seconds
    double ready_wait{};  ///< In refreshes between ready and shown, the mean of the last 10 seconds
};

/// A game that gives a frame every `interval` emulated refreshes to a display that holds 3
/// `delay_ms` is what the GPU and the compositor take, `slow_ms` more for one frame every 10 s.
/// After a third of the time, the display stops for `stop_ms`. What the GPU takes changes slowly by
/// up to `drift_ms`. Every 20 seconds the game gives its frames `late_ms` later at once, then comes
/// back to where it was as fast as FrameLead does.
Result Play(double display_hz, int interval, bool paced, int seconds, double jitter_ms = 0.0,
            double delay_ms = 0.0, double slow_ms = 0.0, double stop_ms = 0.0,
            double drift_ms = 0.0, double late_ms = 0.0) {
    DisplayPace pace;
    Result result;
    const double refresh = 1000.0 / display_hz;
    double now = 1000.0;
    double last_shown = 0.0;
    double last_ready = 0.0;
    double late = 0.0;
    std::deque<double> waiting;
    uint32_t noise = 1;
    const auto at = [](double ms) {
        return DisplayPace::Clock::time_point{
            std::chrono::duration_cast<DisplayPace::Clock::duration>(
                std::chrono::duration<double, std::milli>(ms))};
    };
    const int frames = seconds * 60 / interval;
    for (int frame = 0; frame < frames; ++frame) {
        now += interval * (1000.0 / 60.0) * (1.0 + (paced ? pace.StretchPpm() : 0) / 1e6);
        noise = noise * 1664525 + 1013904223;
        late = frame % (1200 / interval) == 600 / interval
                   ? late_ms
                   : std::max(late - interval * 0.0333, 0.0);
        const double given = now + late + (noise >> 16) / 65536.0 * jitter_ms;
        while (!waiting.empty() && waiting.front() <= given) {
            waiting.pop_front();
        }
        if (waiting.size() >= 3) {
            ++result.lost;
            continue;
        }
        const bool slow = slow_ms > 0.0 && frame % (600 / interval) == 600 / interval - 1;
        const double drift = drift_ms * (0.5 - 0.5 * std::cos(frame * interval / 600.0));
        const double ready =
            std::max(given + delay_ms + drift + (slow ? slow_ms : 0.0), last_ready);
        last_ready = ready;
        double shown =
            (std::floor(std::max(ready, last_shown + refresh * 0.5) / refresh) + 1.0) * refresh;
        const double stop = 1000.0 + seconds * 1000.0 / 3.0;
        if (shown > stop && shown < stop + stop_ms) {
            shown = (std::floor((stop + stop_ms) / refresh) + 1.0) * refresh;
        }
        if (!slow && frame > 60 / interval && shown - last_shown > (interval + 0.5) * refresh) {
            ++result.repeated;
        }
        if (frame > frames / 2) {
            result.most_behind = std::max(result.most_behind, (last_shown - given) / refresh);
        }
        if (frame > frames - 600 / interval) {
            result.wait += (last_shown - ready) / refresh / (600.0 / interval);
            result.ready_wait += (shown - ready) / refresh / (600.0 / interval);
        }
        last_shown = shown;
        waiting.push_back(shown);
        pace.Shown(at(given), at(shown), at(ready));
        result.most_stretch = std::max(result.most_stretch, std::abs(pace.StretchPpm()));
    }
    result.stretch = pace.StretchPpm();
    return result;
}

} // namespace

int main() {
    // What it is for: without it the frames pile up, and some are lost
    Result r = Play(59.95, 1, false, 300, 1.0);
    Check(r.lost > 5, "a slower display loses frames without the pace", r.lost);
    Check(r.most_behind > 1.5, "and the others wait long", r.most_behind);

    for (const double hz : {59.94, 59.95, 59.99, 59.8}) {
        r = Play(hz, 1, true, 300, 1.0);
        Check(r.lost == 0, "no frame is lost", r.lost);
        Check(r.repeated <= 2, "the display always has a frame", r.repeated);
        Check(r.most_behind < 1.5, "the frames wait less than without it", r.most_behind);
        Check(r.ready_wait < 0.55, "zero-queue wait stays under half a refresh", r.ready_wait);
        const double needed = (60.0 / hz - 1.0) * 1e6;
        Check(std::abs(r.stretch - needed) < 200.0, "the stretch is the difference", r.stretch);
    }

    // Displays that keep up need nothing
    for (const double hz : {75.0, 120.0, 144.0, 240.0}) {
        r = Play(hz, 1, true, 60, 1.0);
        Check(r.lost == 0 && r.most_stretch < 100, "a faster display changes nothing", r.most_stretch);
    }

    // The frames of a game at 30 or 20 fps stay away from the refresh of the display
    for (const double hz : {59.94, 59.95, 60.0}) {
        for (const int interval : {2, 3}) {
            for (const double delay : {0.0, 4.0, 8.0, 15.0, 25.0}) {
                r = Play(hz, interval, true, 300, 1.0, delay);
                Check(r.lost == 0, "no frame is lost at 30 fps", r.lost);
                // Dozens without it, each time the refreshes drift past each other
                Check(r.repeated <= 3, "and they are shown evenly", r.repeated);
            }
        }
    }
    // Nor when the GPU takes now a little longer and now a little less
    for (const double hz : {59.94, 59.95, 60.0}) {
        r = Play(hz, 2, true, 300, 3.0, 4.0, 0.0, 0.0, 6.0);
        Check(r.lost == 0 && r.repeated <= 5, "a GPU that takes longer at times", r.repeated);
    }
    // Nor when the moment they are given moves: only a few each of the 15 times
    for (const double hz : {59.94, 59.95, 60.0}) {
        for (const double late : {5.0, 10.0, 16.0}) {
            r = Play(hz, 2, true, 300, 1.0, 1.0, 0.0, 0.0, 0.0, late);
            Check(r.repeated <= 45, "frames given later cost little", r.repeated);
        }
    }
    for (const double hz : {75.0, 144.0, 165.0}) {
        r = Play(hz, 2, true, 60, 1.0);
        Check(std::abs(r.stretch) < 100, "a display that no game follows changes nothing", r.stretch);
    }

    // Frames that take long to reach the display are not frames that wait
    for (const double hz : {59.94, 59.95, 60.0}) {
        for (const double delay : {5.0, 15.0, 20.0, 25.0, 30.0}) {
            r = Play(hz, 1, true, 300, 1.0, delay);
            Check(r.lost == 0, "no frame is lost with a delay", r.lost);
            Check(r.repeated <= 3, "nor does the display run out of frames", r.repeated);
            const double needed = (60.0 / hz - 1.0) * 1e6;
            Check(std::abs(r.stretch - needed) < 200.0, "the delay is no reason to slow down",
                  r.stretch);
        }
    }
    // A single slow frame is not a delay either: the frames behind it catch up
    r = Play(59.94, 1, true, 300, 1.0, 5.0, 20.0);
    Check(r.lost == 0 && r.repeated <= 3, "a slow frame costs nothing more", r.lost + r.repeated);
    Check(r.most_behind < 1.8, "and does not leave the others waiting", r.most_behind);

    // The display stops for a moment: the backlog drains smoothly without skipping frames
    for (const double delay : {0.0, 5.0, 15.0, 25.0, 30.0}) {
        r = Play(59.95, 1, true, 60, 1.0, delay, 0.0, 100.0);
        Check(r.ready_wait < 0.65, "no frame waits long after a stop", r.ready_wait);
        Check(r.repeated <= 6, "and the display still has its frames", r.repeated);
        r = Play(59.95, 1, true, 600, 1.0, delay);
        Check(r.repeated <= 3, "nor is one repeated without a stop", r.repeated);
        Check(r.ready_wait < 0.50, "and they wait less than half a refresh", r.ready_wait);
    }

    // A 50 Hz display cannot be followed: the emulated speed stays within the limit
    r = Play(50.0, 1, true, 60, 1.0);
    Check(r.most_stretch <= DisplayPace::MAX_STRETCH_PPM, "the stretch is limited", r.most_stretch);

    DisplayPace pace;
    const DisplayPace::Clock::time_point start{1h};
    pace.Shown(start, start + 200ms);
    pace.Shown(start + 1ms, start + 217ms);
    Check(pace.StretchPpm() > 0, "a frame that waits stretches the refresh", pace.StretchPpm());
    pace.Lost();
    Check(pace.StretchPpm() == 0, "and nothing is left once the display is unknown", pace.StretchPpm());
    pace.Shown(start + 60ms, start + 73ms);
    Check(pace.StretchPpm() == 0, "the next frame starts anew", pace.StretchPpm());
    return failures == 0 ? 0 : 1;
}
