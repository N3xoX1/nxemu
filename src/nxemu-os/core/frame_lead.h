// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace Core {

/// A game that draws faster than the console leaves its finished frame waiting for the next refresh
/// of the emulated display, and what the player did is seen that much later. This finds how long
/// after a refresh the next frame of the game is ready, so that the host can show it right then.
/// The frames keep the regular pace of the emulated display: only its phase changes, slowly, and it
/// allows for the slowest frame of the last seconds. The game itself sees the display it always saw.
///
/// Some games keep one more finished frame in their queue. When it always comes in time, it is the
/// one to show: that is a whole refresh earlier.
///
/// When the host display itself paces frames to a regular 60 Hz refresh (DisplayPace), the display
/// already aligns presentation to vblanks, so holding frames behind a second cushion here only adds
/// latency and fights DisplayPace on spikes. In that case we show the chosen depth as soon as it is
/// safe from hitting an earlier host refresh.
///
/// All the times are in nanoseconds of one host clock.
class FrameLead {
public:
    /// Kept between the slowest frame and the moment it is shown
    static constexpr int64_t MARGIN_NS = 1'500'000;
    /// Showing the frames less early than this is not worth it
    static constexpr int64_t MIN_LEAD_NS = 1'000'000;
    /// When the pace of the display follows a 60 Hz one, how much later than usual a frame may be and
    /// still be shown in time: DisplayPace makes up for that much, and what is above it is waited for
    /// here.
    static constexpr int64_t PACED_BUDGET_NS = 9'500'000;
    /// How much earlier than the one before it a frame may be shown, as a part of the refresh. The
    /// pace of the display (yuzu_video_core/display_pace.h) keeps up with less than 5 in 1000, so
    /// the time gained here does not become a wait in front of the display.
    static constexpr int64_t STEP_PER_MILLE = 2;
    static constexpr int64_t BUCKET_NS = 1'000'000'000;
    static constexpr std::size_t MIN_BUCKETS = 4;

    /// A refresh of the display: to keep one picture ready, it is shown that much later
    static constexpr int64_t ONE_PICTURE_NS = 1'000'000'000 / 60;
    /// A game at 30 fps shows a frame that comes too late for twice as long, and a heavy frame may
    /// need the host GPU for a few ms more than the wait in front of the display makes up for
    static constexpr int64_t SLOW_GAME_NS = 6'000'000;

    /// The least that keeps the frames regular, for a game that shows one each `period`
    static constexpr int64_t LeastReserve(int64_t period) {
        return period > ONE_PICTURE_NS * 3 / 2 ? SLOW_GAME_NS : 0;
    }

    struct EarlyFrame {
        /// How long after the refresh to show it
        int64_t delay;
        /// Which frame: 1 is the one that the next refresh acquires, 2 the one after
        int32_t depth;
    };

    /// Lock-free check: false when unlocked or idle, so hot paths skip all work and locks.
    [[nodiscard]] bool IsActive() const noexcept {
        return active.load(std::memory_order_relaxed);
    }

    /// The emulated display refreshed at `now`, for `period`. It shows `frame` of `queue` from now
    /// on. Returns the frame that can be shown before the next refresh, or nothing when it has to
    /// wait for it. `reserve` is how much longer than needed the frames are kept.
    std::optional<EarlyFrame> OnRefresh(int64_t now, int64_t period, int32_t queue, uint64_t frame,
                                        bool paced_display = false, int64_t reserve = 0) {
        std::scoped_lock lock{mutex};
        if (!running || queue != current_queue || frame < shown_frame ||
            now - last_refresh > period * 4 || std::abs(period - last_period) > period / 50) {
            ResetLocked();
            running = true;
            active.store(true, std::memory_order_relaxed);
            current_queue = queue;
            offset = period;
            bucket_start = now;
        } else {
            if (ready_frame != 0 && frame > shown_frame && ready_frame < frame) {
                // The display took it before the GPU thread was done with it
                Add(0, last_period);
            }
            if (ready_frame < shown_frame + 2) {
                // No second frame came before the refresh
                Add(1, last_period);
            }
        }
        last_refresh = now;
        last_period = period;
        shown_frame = frame;
        if (now - bucket_start >= BUCKET_NS) {
            bucket_start = now;
            // A second without a frame tells nothing
            if (latest[0][current] != 0) {
                known = std::min(known + 1, BUCKETS - 1);
                current = (current + 1) % BUCKETS;
                latest[0][current] = latest[1][current] = 0;
            }
        }
        for (std::size_t i = 0; i < 2; i++) {
            if (ready_frame > shown_frame + i) {
                Add(i, 0);
            }
        }
        if (known < MIN_BUCKETS) {
            return std::nullopt;
        }
        const auto slowest = [this](std::size_t i) {
            return *std::max_element(latest[i].begin(), latest[i].end());
        };
        const auto needed = [&](std::size_t i) { return slowest(i) + MARGIN_NS; };
        const int64_t second = needed(1);
        const bool use_depth2 = second <= period - MIN_LEAD_NS;
        int64_t target;
        if (paced_display) {
            // The host FIFO display already aligns scanout to vblanks, so avoid stacking a second
            // delay cushion here. Only keep a floor if a heavy 30 fps frame could otherwise span
            // across two 60 Hz refreshes and cause a short frame.
            const int64_t s = slowest(use_depth2 ? 1 : 0);
            const int64_t delay = std::max<int64_t>(0, s - PACED_BUDGET_NS);
            target = use_depth2 ? delay - period : delay;
        } else {
            target = use_depth2 ? second - period : needed(0);
        }
        target += reserve;
        offset = std::min(std::max(target, offset - period * STEP_PER_MILLE / 1000), period);
        if (offset > period - MIN_LEAD_NS) {
            return std::nullopt;
        }
        if (offset < 0 && offset > -MIN_LEAD_NS) {
            // Right before the next refresh, which could come first: right after this one is the same
            return EarlyFrame{0, 1};
        }
        return offset < 0 ? EarlyFrame{offset + period, 2} : EarlyFrame{offset, 1};
    }

    /// Any thread: the GPU thread is done with a frame that the game queued
    void OnFrameReady(int64_t now, int32_t queue, uint64_t frame) {
        if (!active.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock lock{mutex};
        if (!running || queue != current_queue) {
            return;
        }
        ready_frame = std::max(ready_frame, frame);
        if (frame == shown_frame + 1 || frame == shown_frame + 2) {
            Add(frame - shown_frame - 1, now - last_refresh);
        }
    }

    /// Any thread: the game queued a frame, and the GPU thread is done with it once it has reached
    /// these fences. Returns what to give to OnFenceReached for each one.
    uint32_t ExpectFences(int32_t queue, uint64_t frame, uint32_t num_fences) {
        std::scoped_lock lock{mutex};
        const uint32_t ticket = next_ticket++;
        expected[ticket % expected.size()] = {ticket, num_fences, queue, frame};
        return ticket;
    }
    void OnFenceReached(int64_t now, uint32_t ticket) {
        int32_t queue;
        uint64_t frame;
        {
            std::scoped_lock lock{mutex};
            ExpectedFrame& entry = expected[ticket % expected.size()];
            if (entry.ticket != ticket || entry.num_fences == 0 || --entry.num_fences != 0) {
                return;
            }
            queue = entry.queue;
            frame = entry.frame;
        }
        OnFrameReady(now, queue, frame);
    }

    /// The frame to show early is not there yet: call `wake` as soon as the game queues it
    void WaitForFrame(bool wait) {
        if (!wait && !waiting_flag.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock lock{mutex};
        waiting = wait;
        waiting_flag.store(wait, std::memory_order_release);
    }
    void SetWake(std::function<void()> wake_) {
        std::scoped_lock lock{mutex};
        wake = std::move(wake_);
        waiting = false;
        waiting_flag.store(false, std::memory_order_release);
    }
    void OnFrameQueued() {
        if (!waiting_flag.load(std::memory_order_acquire)) {
            return;
        }
        std::scoped_lock lock{mutex};
        if (std::exchange(waiting, false)) {
            waiting_flag.store(false, std::memory_order_release);
            if (wake) {
                wake();
            }
        }
    }

    void Reset() {
        if (!active.load(std::memory_order_relaxed) &&
            !waiting_flag.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock lock{mutex};
        ResetLocked();
    }

private:
    void Add(std::size_t i, int64_t after_refresh) {
        latest[i][current] =
            std::max(latest[i][current], std::clamp<int64_t>(after_refresh, 1, last_period));
    }

    void ResetLocked() {
        latest = {};
        current = known = 0;
        ready_frame = shown_frame = 0;
        running = false;
        waiting = false;
        active.store(false, std::memory_order_relaxed);
        waiting_flag.store(false, std::memory_order_release);
    }

    struct ExpectedFrame {
        uint32_t ticket{};
        uint32_t num_fences{};
        int32_t queue{};
        uint64_t frame{};
    };

    std::atomic<bool> active{false};
    std::atomic<bool> waiting_flag{false};
    std::mutex mutex;
    static constexpr std::size_t BUCKETS = 20;
    /// When the slowest frame of each of the last seconds was ready, for the next frame of the queue
    /// and for the one after
    std::array<std::array<int64_t, BUCKETS>, 2> latest{};
    std::size_t current{};
    std::size_t known{};
    int64_t bucket_start{};
    int64_t last_refresh{};
    int64_t last_period{};
    /// When the frames are shown, from the refresh before the one that acquires them
    int64_t offset{};
    uint64_t shown_frame{};
    uint64_t ready_frame{};
    int32_t current_queue{};
    bool running{};
    bool waiting{};
    /// The frames that the GPU thread still has to reach: many more than a queue holds, so that one
    /// whose fences never come is forgotten
    std::array<ExpectedFrame, 64> expected{};
    uint32_t next_ticket{1};
    std::function<void()> wake;
};

} // namespace Core
