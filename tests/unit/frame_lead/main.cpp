// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdio>
#include <functional>
#include <optional>

#include "nxemu-os/core/frame_lead.h"

using Core::FrameLead;

namespace {

int failures = 0;

void Check(bool condition, const char* what, double value) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s (%g)\n", what, value);
        ++failures;
    }
}

constexpr int64_t MS = 1'000'000;
constexpr int64_t PERIOD = 16'666'667;

struct Result {
    int early{};             ///< Frames shown before the refresh that acquires them
    int late{};              ///< Of those, the ones that were not ready in time
    double last_delay{-1.0}; ///< In ms, or -1 when the last frame had to wait for the refresh
    int last_depth{};
    double most_step{};      ///< The largest change between two frames in a row, in ms
};

/// A game whose frame `n` is ready `ready(n)` ns after refresh n, which shows the frame before it.
/// It has `ahead` more frames in the queue.
Result Play(FrameLead& lead, int seconds, int64_t period, int ahead,
            const std::function<int64_t(int)>& ready, int64_t start = 1000 * MS) {
    Result result;
    double previous = -1.0;
    for (int n = 1; n <= seconds * int64_t{1'000'000'000} / period; n++) {
        const int64_t refresh = start + n * period;
        const std::optional<FrameLead::EarlyFrame> early = lead.OnRefresh(refresh, period, 7, n);
        // On one scale for both frames
        std::optional<int64_t> delay;
        if (early) {
            delay = early->delay - (early->depth - 1) * period;
            result.last_depth = early->depth;
        }
        const int64_t after = ready(n);
        lead.OnFrameReady(refresh + after, 7, n + 1 + ahead);
        result.last_delay = early ? static_cast<double>(*delay) / MS : -1.0;
        if (delay) {
            result.early++;
            result.late += ahead == 0 && after > *delay;
            if (result.early > 1) {
                result.most_step = std::max(result.most_step, previous - result.last_delay);
            }
        }
        previous = result.last_delay;
    }
    return result;
}

} // namespace

int main() {
    {
        FrameLead lead;
        const Result r = Play(lead, 30, PERIOD, 0, [](int n) { return (5 + n % 3) * MS; });
        Check(r.last_delay > 8.4 && r.last_delay < 8.6, "shown once the slowest frame is ready", r.last_delay);
        Check(r.late == 0, "no late frame", r.late);
        Check(r.most_step < 0.06, "the phase changes slowly", r.most_step);
        Check(r.early > 23 * 60, "nearly all the frames are early", r.early);
    }
    {
        FrameLead lead;
        const Result r = Play(lead, 30, 2 * PERIOD, 0, [](int) { return 12 * MS; });
        Check(r.last_delay > 13.4 && r.last_delay < 13.6, "the same at 30 frames per second", r.last_delay);
    }
    {
        FrameLead lead;
        const Result r = Play(lead, 30, PERIOD, 0, [](int n) { return (n % 2 ? 4 : 16) * MS; });
        Check(r.early == 0, "a game that needs the whole refresh keeps it", r.early);
    }
    {
        // One more frame in the queue: it is the one to show, nearly a refresh earlier
        FrameLead lead;
        const Result r = Play(lead, 30, PERIOD, 1, [](int) { return 5 * MS; });
        Check(r.last_depth == 2, "the second frame of the queue", r.last_depth);
        Check(r.last_delay > -10.2 && r.last_delay < -10.1, "as soon as it is ready", r.last_delay);
        // Once, it leaps over the moment right before the refresh
        Check(r.most_step < 1.06, "slowly here too", r.most_step);
    }
    {
        // Now and then it is not there in time, so the first one is shown
        FrameLead lead;
        const Result r = Play(lead, 30, PERIOD, 1, [](int n) { return (n % 200 ? 5 : 16) * MS; });
        Check(r.last_depth == 1, "the first frame of the queue", r.last_depth);
        Check(r.last_delay > 1.4 && r.last_delay < 1.6, "that was ready before", r.last_delay);
    }
    {
        FrameLead lead;
        Play(lead, 20, PERIOD, 0, [](int) { return 4 * MS; });
        int64_t now = 60'000 * MS;
        // A pause starts over
        Check(!lead.OnRefresh(now, PERIOD, 7, 5000), "nothing is known after a pause", 0);
        const Result r = Play(lead, 20, PERIOD, 0, [](int n) { return (n == 900 ? 10 : 4) * MS; },
                              now + PERIOD);
        Check(r.late == 1, "one slow frame is late", r.late);
        Check(r.last_delay > 11.0, "and the next ones leave it room", r.last_delay);
        now += 21'100 * MS;
        Check(!lead.OnRefresh(now, PERIOD, 8, 1), "nothing is known about another game", 0);
    }
    {
        FrameLead lead;
        int wakes = 0;
        lead.SetWake([&] { wakes++; });
        lead.OnFrameQueued();
        Check(wakes == 0, "nobody waits", wakes);
        lead.WaitForFrame(true);
        lead.OnFrameQueued();
        lead.OnFrameQueued();
        Check(wakes == 1, "one wake up for one wait", wakes);
        lead.WaitForFrame(true);
        lead.SetWake({});
        lead.OnFrameQueued();
        Check(wakes == 1, "none once it is gone", wakes);
    }
    {
        // On a paced 60 Hz FIFO display, fast frames are shown immediately (no double cushion)
        // while heavy 30 fps frames keep a floor so they cannot jump onto an earlier vblank.
        FrameLead lead;
        std::optional<FrameLead::EarlyFrame> last;
        for (int n = 1; n <= 30 * 30; n++) {
            const int64_t refresh = 1000 * MS + n * 2 * PERIOD;
            last = lead.OnRefresh(refresh, 2 * PERIOD, 7, n, true);
            lead.OnFrameReady(refresh + 10 * MS, 7, n + 1);
        }
        Check(last.has_value() && last->depth == 1 && last->delay < 1 * MS,
              "paced 30 fps fast frame needs no extra hold", last ? last->delay / double(MS) : -1.0);
        lead.Reset();
        Check(!lead.IsActive(), "reset clears active flag", lead.IsActive());
        for (int n = 1; n <= 30 * 30; n++) {
            const int64_t refresh = 1000 * MS + n * 2 * PERIOD;
            last = lead.OnRefresh(refresh, 2 * PERIOD, 7, n, true);
            lead.OnFrameReady(refresh + 20 * MS, 7, n + 1);
        }
        Check(last.has_value() && last->depth == 1 && last->delay > 10 * MS && last->delay < 11 * MS,
              "paced 30 fps heavy frame keeps floor", last ? last->delay / double(MS) : -1.0);
    }
    {
        // The GPU thread is done with the frames only after the refresh that acquires them, though
        // the game queues them long before: showing them early gains nothing
        FrameLead lead;
        std::optional<FrameLead::EarlyFrame> last;
        int early_frames = 0;
        uint32_t ticket = 0;
        for (int n = 1; n <= 30 * 60; n++) {
            const int64_t refresh = 1000 * MS + n * PERIOD;
            last = lead.OnRefresh(refresh, PERIOD, 7, n);
            early_frames += last.has_value();
            lead.OnFenceReached(refresh + 2 * MS, ticket);
            ticket = lead.ExpectFences(7, n + 1, 1);
        }
        Check(early_frames == 0, "a GPU thread that is late", early_frames);
    }
    {
        // A frame with two fences is ready at the last one
        FrameLead lead;
        std::optional<FrameLead::EarlyFrame> last;
        for (int n = 1; n <= 30 * 60; n++) {
            const int64_t refresh = 1000 * MS + n * PERIOD;
            last = lead.OnRefresh(refresh, PERIOD, 7, n);
            const uint32_t ticket = lead.ExpectFences(7, n + 1, 2);
            lead.OnFenceReached(refresh + 3 * MS, ticket);
            lead.OnFenceReached(refresh + 8 * MS, ticket);
            lead.OnFenceReached(refresh + 15 * MS, ticket); // One too many counts for nothing
        }
        Check(last && last->depth == 1 && last->delay == 8 * MS + FrameLead::MARGIN_NS,
              "the last fence counts", last ? last->delay / double(MS) : -1.0);
        // The fences of one frame never come: it is forgotten, and its late end changes nothing
        const uint32_t lost = lead.ExpectFences(7, 1802, 1);
        for (int i = 0; i < 64; i++) {
            lead.ExpectFences(7, 1802, 1);
        }
        lead.OnFenceReached(1000 * MS + 1800 * PERIOD + 16 * MS, lost);
        last = lead.OnRefresh(1000 * MS + 1801 * PERIOD, PERIOD, 7, 1801);
        Check(last && last->delay == 8 * MS + FrameLead::MARGIN_NS, "a lost frame is forgotten",
              last ? last->delay / double(MS) : -1.0);
    }
    Check(FrameLead::LeastReserve(PERIOD * 1005 / 1000) == 0, "60 fps needs no reserve", 0);
    Check(FrameLead::LeastReserve(2 * PERIOD) == FrameLead::SLOW_GAME_NS, "30 fps has a small one", 0);
    // With a picture kept ready the frames are a whole refresh later. That must not be right before
    // the next refresh, which could come first: the frame would then be shown too late.
    for (const int interval : {1, 2}) {
        FrameLead lead;
        const int64_t period = interval * PERIOD + 14'000;
        int close = 0, early_frames = 0;
        std::optional<FrameLead::EarlyFrame> last;
        for (int n = 1; n <= 30 * 60 / interval; n++) {
            const int64_t refresh = 1000 * MS + n * period;
            last = lead.OnRefresh(refresh, period, 7, n, true, FrameLead::ONE_PICTURE_NS);
            early_frames += last.has_value();
            close += last && last->delay > period - FrameLead::MIN_LEAD_NS;
            lead.OnFrameReady(refresh + 1 * MS, 7, n + 3 - interval);
        }
        Check(close == 0, "never right before the refresh", close);
        Check(early_frames > 20 * 60 / interval, "a picture kept ready is still early", early_frames);
        Check(last && last->depth == 1 && last->delay == (interval == 1 ? 0 : FrameLead::ONE_PICTURE_NS),
              "one refresh later than the least", last ? last->delay / double(MS) : -1.0);
    }
    if (failures == 0) {
        std::puts("frame_lead: all checks passed");
    }
    return failures != 0;
}
