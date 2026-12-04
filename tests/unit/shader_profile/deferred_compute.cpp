// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/deferred_compute_tracker.h"

#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Check(bool ok, const char* msg) {
    if (!ok) {
        throw std::runtime_error(std::string("DeferredComputeTracker regression: ") + msg);
    }
}

struct MockPayload {
    int id{};
    bool ready{};
};

using Tracker = VideoCommon::DeferredComputeTracker<MockPayload>;

Tracker::Entry MakeEntry(const void* tag, int32_t channel, int id, bool ready,
                         std::vector<VideoCommon::DeferredRange> writes,
                         std::vector<VideoCommon::DeferredRange> reads = {}) {
    Tracker::Entry entry;
    entry.pipeline_tag = tag;
    entry.channel_id = channel;
    entry.written_ranges = std::move(writes);
    entry.read_only_ranges = std::move(reads);
    entry.payload = {.id = id, .ready = ready};
    return entry;
}

} // namespace

int main() try {
    const auto* pipe_a = reinterpret_cast<const void*>(0x1001);
    const auto* pipe_b = reinterpret_cast<const void*>(0x1002);
    const auto* pipe_c = reinterpret_cast<const void*>(0x1003);

    // 1. Range overlap / containment edge cases including u64 overflow saturation.
    {
        Check(!VideoCommon::RangesOverlap(0x1000, 0x100, 0x1100, 0x100), "adjacent ranges must not overlap");
        Check(VideoCommon::RangesOverlap(0x1000, 0x101, 0x1100, 0x100), "touching interior must overlap");
        Check(!VideoCommon::RangesOverlap(0x1000, 0, 0x1000, 0x100), "zero-size range never overlaps");
        constexpr uint64_t top = std::numeric_limits<uint64_t>::max() - 16;
        Check(VideoCommon::RangesOverlap(top, 100, top + 8, 100), "overflow-safe overlap");
        Check(VideoCommon::RangeContains(0x1000, 0x2000, 0x1500, 0x1000), "full containment");
        Check(!VideoCommon::RangeContains(0x1000, 0x2000, 0x2500, 0x1000), "partial overlap is not containment");
    }

    // 2. Empty fast path and rejecting empty written ranges.
    {
        Tracker tracker;
        Check(tracker.Empty() && tracker.Size() == 0, "starts empty");
        Check(!tracker.OverlapsWritten(0x1000, 0x100), "empty overlaps written");
        Check(!tracker.OverlapsAny(0x1000, 0x100), "empty overlaps any");
        Check(!tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {})), "rejects entry with no writes");
        Check(tracker.Empty(), "still empty after rejected enqueue");
    }

    // 3. Repeated dispatches of the same pipeline writing the same buffer are never dropped
    //    (multi-pass / iterative updates must all replay in strict FIFO order).
    {
        Tracker tracker;
        for (int pass = 0; pass < 5; ++pass) {
            Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, pass, false, {{0x10000, 0x4000}},
                                               {{0x20000, 0x1000}})),
                  "multi-pass enqueue must succeed");
        }
        Check(tracker.Size() == 5, "all 5 passes targeting the same buffer stay queued");
        auto flushed = tracker.TakeForReadHazard(0x10100, 0x100);
        Check(flushed.size() == 5, "read hazard returns all 5 passes");
        for (int pass = 0; pass < 5; ++pass) {
            Check(flushed[static_cast<size_t>(pass)].payload.id == pass,
                  "multi-pass dispatches execute in strict FIFO order");
        }
        Check(tracker.Empty(), "tracker empty after flush");
    }

    // 4. TakeReady allows independent ready entries past unbuilt ones, but preserves RAW/WAW/WAR.
    {
        Tracker tracker;
        // Entry 1 (not ready) writes A
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {{0x1000, 0x1000}})), "enqueue 1");
        // Entry 2 (ready) reads A, writes B -> BLOCKED by entry 1 (RAW)
        Check(tracker.TryEnqueue(MakeEntry(pipe_b, 0, 2, true, {{0x3000, 0x1000}},
                                           {{0x1000, 0x1000}})),
              "enqueue 2");
        // Entry 3 (ready) writes C (disjoint) -> CAN run immediately
        Check(tracker.TryEnqueue(MakeEntry(pipe_c, 0, 3, true, {{0x5000, 0x1000}})), "enqueue 3");

        auto ready = tracker.TakeReady([](const MockPayload& p) { return p.ready; });
        Check(ready.size() == 1 && ready[0].payload.id == 3,
              "only independent ready entry runs while dependent entry waits");
        Check(tracker.Size() == 2, "2 entries remain pending");

        // Now both ready -> must drain in FIFO order (1 then 2).
        auto all_ready = tracker.TakeReady([](const MockPayload&) { return true; });
        Check(all_ready.size() == 2 && all_ready[0].payload.id == 1 && all_ready[1].payload.id == 2,
              "dependent chain drains in strict FIFO order");
        Check(tracker.Empty(), "empty after draining chain");
    }

    // 5. Read hazard extracts target AND transitive earlier producer dependencies, leaving unrelated intact.
    {
        Tracker tracker;
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {{0x1000, 0x1000}})), "enqueue A");
        Check(tracker.TryEnqueue(MakeEntry(pipe_b, 0, 2, false, {{0x2000, 0x1000}},
                                           {{0x1800, 0x400}})),
              "enqueue B depending on A");
        Check(tracker.TryEnqueue(MakeEntry(pipe_c, 0, 3, false, {{0x9000, 0x1000}})),
              "enqueue unrelated C");

        Check(tracker.OverlapsWritten(0x2000, 0x10), "B output overlaps written");
        Check(!tracker.OverlapsWritten(0x5000, 0x10), "unwritten range does not overlap");
        auto flushed = tracker.TakeForReadHazard(0x2200, 0x100);
        Check(flushed.size() == 2 && flushed[0].payload.id == 1 && flushed[1].payload.id == 2,
              "readback of B extracts A then B in FIFO order");
        Check(tracker.Size() == 1 && tracker.OverlapsWritten(0x9000, 0x10),
              "unrelated C remains deferred");
    }

    // 6. Write hazard: full output overwrite cancels; partial overwrite or read-only overwrite flushes.
    {
        Tracker tracker;
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {{0x1000, 0x1000}})),
              "enqueue fully-overwritten A");
        Check(tracker.TryEnqueue(MakeEntry(pipe_b, 0, 2, false, {{0x4000, 0x1000}})),
              "enqueue partially-overwritten B");
        Check(tracker.TryEnqueue(MakeEntry(pipe_c, 0, 3, false, {{0x8000, 0x1000}},
                                           {{0x6000, 0x1000}})),
              "enqueue C reading 0x6000");

        // Full overwrite of A -> cancelled with no stall/replay.
        auto w1 = tracker.TakeForWriteHazard(0x1000, 0x1000, true);
        Check(w1.empty() && !tracker.OverlapsWritten(0x1000, 0x1000) && tracker.Size() == 2,
              "full overwrite cancels without replay");

        // Partial overwrite of B -> must flush B before applying write.
        auto w2 = tracker.TakeForWriteHazard(0x4100, 0x100);
        Check(w2.size() == 1 && w2[0].payload.id == 2, "partial overwrite flushes B");

        // Write to C's read-only input -> must flush C before overwriting input.
        auto w3 = tracker.TakeForWriteHazard(0x6000, 0x1000);
        Check(w3.size() == 1 && w3[0].payload.id == 3, "read-only input overwrite flushes C");
        Check(tracker.Empty(), "all handled");
    }

    // 7. Write hazard does NOT cancel an entry if a later pending entry reads its output.
    {
        Tracker tracker;
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {{0x1000, 0x1000}})), "enqueue A");
        Check(tracker.TryEnqueue(MakeEntry(pipe_b, 0, 2, false, {{0x2000, 0x1000}},
                                           {{0x1000, 0x1000}})),
              "enqueue B reading A");

        auto flushed = tracker.TakeForWriteHazard(0x1000, 0x1000, true);
        Check(flushed.size() == 2 && flushed[0].payload.id == 1 && flushed[1].payload.id == 2,
              "overwriting A when B reads A flushes A then B instead of cancelling A");
        Check(tracker.Empty(), "empty after chain flush");
    }

    // 7b. A write reported after the fact (CPU write gathered from dirty memory, widened to
    //     64-byte blocks) never cancels, even when it covers every output of the entry.
    {
        Tracker tracker;
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {{0x1010, 0x10}})),
              "enqueue small writer");
        auto flushed = tracker.TakeForWriteHazard(0x1000, 0x40);
        Check(flushed.size() == 1 && flushed[0].payload.id == 1,
              "write without allow_cancel extracts instead of cancelling");
        Check(tracker.Empty(), "empty after extract");
    }

    // 8. Unmap cancels entries writing into unmapped memory and flushes entries reading it.
    {
        Tracker tracker;
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 0, 1, false, {{0x1000, 0x1000}})),
              "enqueue writer to unmapped region");
        Check(tracker.TryEnqueue(MakeEntry(pipe_b, 0, 2, false, {{0x5000, 0x1000}},
                                           {{0x1000, 0x1000}})),
              "enqueue reader from unmapped region");

        auto unmap_flush = tracker.TakeForUnmap(0x1000, 0x1000);
        Check(unmap_flush.size() == 1 && unmap_flush[0].payload.id == 2,
              "unmap cancels writer into unmapped memory and flushes reader before unmap");
        Check(tracker.Empty(), "empty after unmap");
    }

    // 9. Capacity cap, channel cancellation, and Clear.
    {
        Tracker tracker;
        Check(tracker.TryEnqueue(MakeEntry(pipe_a, 1, 1, false, {{0x1000, 0x100}}), 2), "cap 1/2");
        Check(tracker.TryEnqueue(MakeEntry(pipe_b, 2, 2, false, {{0x2000, 0x100}}), 2), "cap 2/2");
        Check(!tracker.TryEnqueue(MakeEntry(pipe_c, 1, 3, false, {{0x3000, 0x100}}), 2),
              "refuses enqueue past max_entries");
        tracker.CancelChannel(1);
        Check(tracker.Size() == 1 && tracker.OverlapsWritten(0x2000, 0x100),
              "CancelChannel removes only channel 1");
        tracker.Clear();
        Check(tracker.Empty(), "Clear empties tracker");
    }

    std::cout << "DeferredComputeTracker tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
