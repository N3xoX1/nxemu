// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace VideoCore {

/// Keeps the emulated display in phase with a host display of about 60 Hz that makes the frames
/// wait for its refresh (59.94, 59.95 or 60.00 Hz), without piling frames up in front of it.
///
/// What it controls is how long a frame waits between the end of its GPU work (`ready`) and its
/// picture (`shown`). That wait has a part that nothing can shorten, what the compositor and the
/// display take: `floor`. It is only known once a frame missed its refresh, from how long before
/// that refresh it was ready. The frames are kept `margin` above it, which follows how irregular
/// the frames of the last 20 seconds were, and those that missed their refresh for longer.
///
/// At 30 fps a frame may also come too early: the refresh before its own is free, and it would be
/// shown then. So the frame that the GPU was the fastest with has to come after that one.
///
/// After the display stopped for a moment, the frames that piled up are caught up with by making
/// the emulated refresh up to 0.5 % longer. No frame is left out.
///
/// Without `ready`, the wait behind the frame before is used, with a whole refresh of reserve.
class DisplayPace {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::nanoseconds REFRESH{1'000'000'000 / 60};
    /// How much longer or shorter the emulated refresh may last: neither is seen nor heard
    static constexpr int32_t MAX_STRETCH_PPM = 5000;
    static constexpr int32_t MIN_STRETCH_PPM = -2500;

    /// One thread: a frame of the game was given to the display, then shown. The GPU was done with
    /// it at `ready`, if that is known.
    void Shown(Clock::time_point given, Clock::time_point shown, Clock::time_point ready = {}) {
        if (state.last_given == Clock::time_point{}) {
            state.last_given = given;
            state.last_shown = shown;
            state.bucket_start = shown;
            state.grid = shown;
            return;
        }
        if (ready != Clock::time_point{}) {
            ShownTimed(given, ready, shown);
            return;
        }
        ShownFallback(given, shown);
    }

    /// Any thread: the refresh rate of the host display in Hz, 0 when it is unknown
    void SetDisplayRate(float hz) {
        other_rate.store(hz > 0.0f && std::abs(hz - 60.0f) > 1.0f, std::memory_order_relaxed);
    }

    /// Any thread: at 60 fps, whether one more finished frame waits in front of the display
    void KeepOneMore(bool keep) {
        one_more.store(keep, std::memory_order_relaxed);
    }

    /// The same thread as Shown: nothing tells when this frame was shown
    void Lost() {
        state = State{};
        Stop();
    }

    /// Any thread: the display no longer makes the frames wait for its refresh
    void Stop() {
        stretch.store(0, std::memory_order_relaxed);
        paced.store(false, std::memory_order_relaxed);
    }

    /// Any thread: how much longer (or shorter if negative) the emulated refresh must last, in ppm
    [[nodiscard]] int32_t StretchPpm() const {
        return stretch.load(std::memory_order_relaxed);
    }

    /// Any thread: true while the emulated display follows a regular ~60 Hz display
    [[nodiscard]] bool IsPaced() const {
        return paced.load(std::memory_order_relaxed);
    }

private:
    static constexpr int SLOW_GAME_FRAMES = 8;
    static constexpr int MISS_FRAMES = 60;
    static constexpr int SYNCED_FRAMES = 30;
    static constexpr int DOUBT_FRAMES = 20 * 60;
    static constexpr int TRY_AGAIN_FRAMES = 2 * 60 * 60;
    static constexpr std::size_t BUCKETS = 20;
    static constexpr std::chrono::seconds BUCKET{1};
    static constexpr std::chrono::seconds LONGEST_MISS{600};

    // In refreshes of 1/60 s
    /// What the display takes at least, as long as no missed refresh told how much it is
    static constexpr double USUAL_FLOOR = 0.10;
    static constexpr double MAX_FLOOR = 4.0;
    static constexpr double MIN_MARGIN = 0.26;
    static constexpr double BASE_MARGIN = 0.14;
    /// A game at 30 fps shows a missed refresh for twice as long
    static constexpr double MIN_MARGIN_SLOW = 0.45;
    static constexpr double BASE_MARGIN_SLOW = 0.25;
    /// With more, the frames that are early would reach the refresh before
    static constexpr double MAX_MARGIN = 0.68;
    static constexpr double MAX_LATE = 0.65;
    /// No margin helps a frame that comes this late
    static constexpr double HOPELESS = 0.80;
    /// How long after the refresh before its own the fastest frame has to come
    static constexpr double EARLY_GUARD = 0.12;
    static constexpr double MAX_EARLY = 0.25;
    /// From this wait above the floor on, a frame waits behind another one
    static constexpr double QUEUED = 0.85;
    static constexpr double PPM_PER_REFRESH = 5000.0;
    static constexpr double SLOW_GAME_PPM = 30000.0;
    static constexpr double LEARN_PPM = 1.5;
    /// For the wait behind the frame before, when `ready` is unknown
    static constexpr double FREE_WAIT = 0.25;

    struct State {
        Clock::time_point last_shown{};
        Clock::time_point last_given{};

        /// When the pictures of a 60 Hz display come
        Clock::time_point grid{};
        double last_off{};
        int off_grid_frames{};
        int grid_moves{};
        int frames_since_move{};
        int faster_display_frames{};
        int faster_display_wait{TRY_AGAIN_FRAMES};
        double uneven{};
        int synced_frames{};
        bool waited{};

        double floor{USUAL_FLOOR};
        /// How long the last frames that did not miss their refresh waited
        std::array<double, 32> waits{};
        std::size_t next_wait{};
        int frames_since_doubt{DOUBT_FRAMES};
        int try_again_after{TRY_AGAIN_FRAMES};
        int frames_until_try{};

        /// How much later than usual the latest frame of each of the last seconds was
        std::array<double, BUCKETS> late{};
        /// How much earlier than usual the earliest frame was, and the least that the GPU took
        std::array<double, BUCKETS> early{};
        std::array<double, BUCKETS> least_gpu_time{};
        std::size_t bucket{};
        Clock::time_point bucket_start{};
        /// The same for the frames that missed their refresh
        double missed_by{};
        Clock::time_point missed_until{};
        std::chrono::seconds remember_miss{60};
        bool has_gpu_time{};
        double usual_gpu_time{};
        double margin{MIN_MARGIN};

        double average{};
        /// From the frame that is given to its picture
        double travel{};
        /// The last picture came a refresh too early
        bool hurried{};
        double slower{};
        int slow_frames{};
        double last_gap{1.0};
        double usual_gap{1.0};
        int frames_since_miss{2 * MISS_FRAMES};
        bool missing{};

        Clock::duration delay{};
        Clock::duration least_delay{};
        int frames_since_gap{};
    };

    static double Refreshes(Clock::duration time) {
        return std::chrono::duration<double>(time) / REFRESH;
    }

    void SetStretch(double ppm) {
        stretch.store(
            static_cast<int32_t>(std::clamp(ppm, double{MIN_STRETCH_PPM}, double{MAX_STRETCH_PPM})),
            std::memory_order_relaxed);
    }

    /// The pictures of a 60 Hz display come at whole refreshes from each other, for ever. When they
    /// move by a part of one and stay there, the display has refreshes in between: at 120 Hz the
    /// frames never wait long enough, and following it would only change the speed of the game.
    void FollowGrid(Clock::time_point shown) {
        state.frames_since_move = std::min(state.frames_since_move + 1, TRY_AGAIN_FRAMES);
        state.faster_display_frames = std::max(state.faster_display_frames - 1, 0);
        const double since = Refreshes(shown - state.grid);
        const double off = since - std::round(since);
        if (std::abs(off) < 0.2) {
            state.grid = shown - std::chrono::duration_cast<Clock::duration>(REFRESH * off * 0.9);
            state.off_grid_frames = 0;
            return;
        }
        // A thread that woke up late moves one picture, not all the ones after it
        const bool same =
            std::abs(off - state.last_off) < 0.15 || std::abs(off - state.last_off) > 0.85;
        state.off_grid_frames = same ? state.off_grid_frames + 1 : 1;
        state.last_off = off;
        if (state.off_grid_frames >= 5) {
            state.grid = shown;
            state.off_grid_frames = 0;
            state.grid_moves = state.frames_since_move < 10 * 60 ? state.grid_moves + 1 : 1;
            state.frames_since_move = 0;
            if (state.grid_moves >= 2) {
                // Look again later, in case the window went to another display
                state.grid_moves = 0;
                state.waited = false;
                state.faster_display_frames = state.faster_display_wait;
                state.faster_display_wait =
                    std::min(state.faster_display_wait * 2, TRY_AGAIN_FRAMES * 64);
            }
        }
    }

    void ShownTimed(Clock::time_point given, Clock::time_point ready, Clock::time_point shown) {
        const double given_gap = Refreshes(given - state.last_given);
        const double shown_gap = Refreshes(shown - state.last_shown);
        state.last_given = given;
        state.last_shown = shown;
        FollowGrid(shown);

        state.slow_frames = given_gap > 1.5 && given_gap < 6.5
                                ? std::min(state.slow_frames + 1, SLOW_GAME_FRAMES)
                                : 0;
        const bool slow_game = state.slow_frames >= SLOW_GAME_FRAMES;
        const double gap = std::clamp(std::round(given_gap), 1.0, 6.0);
        if (gap == state.last_gap) {
            state.usual_gap = gap;
        }
        state.last_gap = gap;

        // On 75, 90, 144 or 165 Hz the pictures are never whole refreshes of 1/60 s apart
        state.uneven +=
            ((std::abs(shown_gap - std::round(shown_gap)) > 0.17 ? 1.0 : 0.0) - state.uneven) /
            24.0;
        if (state.uneven >= 0.20 || state.faster_display_frames > 0 ||
            other_rate.load(std::memory_order_relaxed)) {
            state.synced_frames = 0;
            Stop();
            return;
        }

        double wait = std::clamp(Refreshes(shown - ready), 0.0, 8.0);
        double travel = std::clamp(Refreshes(shown - given), 0.0, 8.0);
        const double gpu_time = std::clamp(Refreshes(ready - given), 0.0, 6.0);
        // Several refreshes without a picture are the display that stopped, one is a frame too
        // late, unless the game itself took a whole refresh more
        const bool stopped = shown_gap > std::max(gap, state.usual_gap) + 1.5;
        const bool longer = shown_gap > state.usual_gap + 0.55;
        const bool missed =
            !stopped && longer && given_gap < state.usual_gap + 0.8 && !state.hurried;
        if (stopped || longer || !slow_game) {
            state.hurried = false;
        } else if (shown_gap < state.usual_gap - 0.55 && given_gap > state.usual_gap - 0.8 &&
                   travel < state.travel - 0.5) {
            state.hurried = true;
        }
        if (state.hurried) {
            // As it would have been at its own refresh
            wait += 1.0;
            travel += 1.0;
        }

        // Frames that wait more than half a refresh cannot be those of a faster display
        state.waited = state.waited || missed || state.hurried || wait > 0.54;
        if (!slow_game && one_more.load(std::memory_order_relaxed)) {
            // All the rest is about the frame behind the one that waits
            wait -= 1.0;
        }

        // How long a frame was ready before the refresh that should have shown it: for one that
        // missed it, the refreshes that it had to wait more do not count, and it can be negative
        const double before = missed ? wait - std::round(shown_gap - state.usual_gap) : wait;
        LearnFloor(before, missed);
        NextBucket(shown);
        if (state.travel == 0.0) {
            state.travel = travel;
        } else if (!missed && !stopped) {
            double& early = state.early[state.bucket];
            early = std::max(early, std::min(travel - state.travel, MAX_EARLY));
            state.travel += (travel - state.travel) / 10.0;
        }
        double& least = state.least_gpu_time[state.bucket];
        least = std::min(least, gpu_time);
        const double target =
            state.floor + Margin(wait, before, gpu_time, missed, stopped, slow_game, shown);

        if (stopped) {
            state.synced_frames = 0;
        } else if (state.uneven < 0.10) {
            state.synced_frames = std::min(state.synced_frames + 1, SYNCED_FRAMES);
        }
        if (!state.waited || state.synced_frames < 8) {
            Stop();
            return;
        }
        Follow(wait, target, missed, slow_game);
        paced.store(state.synced_frames >= SYNCED_FRAMES, std::memory_order_relaxed);
    }

    /// What was left before the refresh that a frame missed was not enough, so the display needs
    /// more than that. A frame that a slow moment made much too late had nothing left, and says
    /// nothing.
    void LearnFloor(double wait, bool missed) {
        if (missed) {
            const double not_enough = std::min(wait + 0.03, MAX_FLOOR);
            // Ready as long before as the others that were in time: the display itself skipped a
            // refresh. When it is nearly the same, a second one tells.
            const double least = *std::min_element(state.waits.begin(), state.waits.end());
            const bool again = state.frames_since_doubt < DOUBT_FRAMES;
            const bool doubt = wait > least && wait < least + 0.05;
            if (doubt) {
                state.frames_since_doubt = 0;
            }
            if (not_enough > state.floor && (wait <= least || (doubt && again))) {
                state.floor = not_enough;
                state.frames_until_try = state.try_again_after;
                state.try_again_after = std::min(state.try_again_after * 2, TRY_AGAIN_FRAMES * 64);
            }
            return;
        }
        state.frames_since_doubt = std::min(state.frames_since_doubt + 1, DOUBT_FRAMES);
        state.waits[state.next_wait] = wait;
        state.next_wait = (state.next_wait + 1) % state.waits.size();
        if (state.floor > USUAL_FLOOR && --state.frames_until_try <= 0) {
            // The display may have become faster since then
            state.floor = USUAL_FLOOR;
        }
        state.floor = std::max(std::min(state.floor, wait), USUAL_FLOOR);
    }

    void Late(double by) {
        state.late[state.bucket] = std::max(state.late[state.bucket], std::min(by, MAX_LATE));
    }

    void NextBucket(Clock::time_point shown) {
        if (state.travel == 0.0) {
            state.least_gpu_time.fill(MAX_FLOOR);
        }
        if (shown - state.bucket_start >= BUCKET) {
            state.bucket_start = shown;
            state.bucket = (state.bucket + 1) % BUCKETS;
            state.late[state.bucket] = 0.0;
            state.early[state.bucket] = 0.0;
            state.least_gpu_time[state.bucket] = MAX_FLOOR;
        }
    }

    /// How much too early the earliest frames come, negative as long as they do not
    double TooEarly() const {
        return state.travel + *std::max_element(state.early.begin(), state.early.end()) -
               *std::min_element(state.least_gpu_time.begin(), state.least_gpu_time.end()) -
               (1.0 + state.floor - EARLY_GUARD);
    }

    /// How far above the floor the frames are kept
    double Margin(double wait, double before, double gpu_time, bool missed, bool stopped,
                  bool slow_game, Clock::time_point shown) {
        const bool queued = wait - state.floor >= QUEUED;
        if (!state.has_gpu_time) {
            state.has_gpu_time = true;
            state.usual_gpu_time = gpu_time;
            state.average = wait;
        } else if (missed) {
            // One that came later than the margin can make up for would be late again anyway
            const double late_by = state.average - before;
            if (late_by < HOPELESS) {
                // Seen by the player: it stays in mind for longer each time
                state.missed_by = std::max(state.missed_by, std::min(late_by, MAX_LATE));
                state.missed_until = shown + state.remember_miss;
                state.remember_miss = std::min(state.remember_miss * 2, LONGEST_MISS);
            }
            Late(late_by < HOPELESS ? late_by : 0.30);
        } else if (!stopped && !queued) {
            // Close to the fastest frames, so that a load that grows counts as well
            state.usual_gpu_time +=
                (gpu_time - state.usual_gpu_time) * (gpu_time < state.usual_gpu_time ? 0.15 : 0.01);
            Late(std::max(gpu_time - state.usual_gpu_time, state.average - wait));
        }
        if (shown > state.missed_until) {
            state.missed_by = 0.0;
        }
        const double most_late =
            std::max(*std::max_element(state.late.begin(), state.late.end()), state.missed_by);
        const double wanted = std::clamp((slow_game ? BASE_MARGIN_SLOW : BASE_MARGIN) + most_late,
                                         slow_game ? MIN_MARGIN_SLOW : MIN_MARGIN, MAX_MARGIN);
        state.margin = std::max(wanted, state.margin - 0.001);
        return state.margin;
    }

    void Follow(double wait, double target, bool missed, bool slow_game) {
        if (slow_game) {
            // A single frame that misses its refresh says nothing about the next ones, two do
            const bool again = missed && state.frames_since_miss < MISS_FRAMES;
            state.frames_since_miss =
                missed ? 0 : std::min(state.frames_since_miss + 1, MISS_FRAMES);
            state.missing = again || (state.missing && state.frames_since_miss < MISS_FRAMES);
            if (state.missing && wait - state.floor < 0.4) {
                // Some frames miss their refresh and this one did not: they all have to come after
                // it
                wait += 1.0;
            }
            state.average = again ? wait : state.average + (wait - state.average) / 10.0;
            state.missing = state.missing && state.average > target + 0.15;
        } else {
            state.missing = false;
            state.frames_since_miss =
                missed ? 0 : std::min(state.frames_since_miss + 1, 2 * MISS_FRAMES);
            state.average += (wait - state.average) / 10.0;
        }
        // Not too early goes before not too late: most frames are as fast as the earliest ones
        const double too_early = slow_game ? TooEarly() : -1.0;
        const double extra = std::max(state.average - target, too_early);
        const bool queued = wait - state.floor >= QUEUED;
        const bool steady = slow_game ? !state.missing && !queued && std::abs(extra) < 0.25
                                      : state.frames_since_miss >= 2 * MISS_FRAMES && !queued &&
                                            std::abs(extra) < 0.85;
        if (steady) {
            state.slower = std::clamp(state.slower + extra * LEARN_PPM, double{MIN_STRETCH_PPM},
                                      double{MAX_STRETCH_PPM});
        }
        if (state.missing || (queued && !slow_game)) {
            SetStretch(MAX_STRETCH_PPM);
            return;
        }
        const double ppm = state.slower + extra * (slow_game ? SLOW_GAME_PPM : PPM_PER_REFRESH);
        // A frame that is nearly too late already: do not bring the next one closer
        SetStretch(wait < target - 0.10 && too_early < 0.0 ? std::min(ppm, 0.0) : ppm);
    }

    void ShownFallback(Clock::time_point given, Clock::time_point shown) {
        const double given_gap = Refreshes(given - state.last_given);
        if (given_gap > 1.5 && given_gap < 6.5) {
            state.last_shown = shown;
            state.last_given = given;
            Stop();
            return;
        }
        UpdateDelayFallback(given, shown);
        const double behind =
            std::clamp(Refreshes(state.last_shown - given - state.delay), 0.0, 8.0);
        state.last_shown = shown;
        state.last_given = given;
        state.average += (behind - state.average) / 16.0;
        const double extra = state.average - FREE_WAIT;
        if (std::abs(extra) < 0.5) {
            state.slower =
                std::clamp(state.slower + extra * LEARN_PPM, 0.0, double{MAX_STRETCH_PPM});
        }
        SetStretch(std::max(state.slower + extra * 4000.0, 0.0));
        paced.store(false, std::memory_order_relaxed);
    }

    void UpdateDelayFallback(Clock::time_point given, Clock::time_point shown) {
        const Clock::duration most =
            std::max(shown - given - std::chrono::duration_cast<Clock::duration>(REFRESH),
                     Clock::duration{});
        state.least_delay = std::min(state.least_delay, most);
        const Clock::duration gap = shown - state.last_shown;
        ++state.frames_since_gap;
        if (gap > REFRESH * 3 / 2) {
            if (stretch.load(std::memory_order_relaxed) != 0 &&
                given - state.last_given < REFRESH * 3 / 2 && gap < REFRESH * 5 / 2 &&
                state.frames_since_gap > 30) {
                if (state.least_delay > state.delay) {
                    state.delay = state.least_delay;
                    state.frames_until_try = state.try_again_after;
                    state.try_again_after =
                        std::min(state.try_again_after * 2, TRY_AGAIN_FRAMES * 64);
                }
                state.least_delay = most;
            }
            state.frames_since_gap = 0;
        }
        if (state.delay > Clock::duration{} && --state.frames_until_try <= 0) {
            state.delay = {};
        }
        state.delay = std::min(state.delay, most);
    }

    State state{};
    std::atomic<int32_t> stretch{};
    std::atomic<bool> paced{};
    std::atomic<bool> other_rate{};
    std::atomic<bool> one_more{};
};
inline DisplayPace display_pace;

} // namespace VideoCore
