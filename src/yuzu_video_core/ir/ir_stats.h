// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Counts and times of the GPU IR, for verify mode and the report

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon::IR {

extern const bool COLLECT_STATS;

/// One block entry or emit in 64 is timed: two clock reads each would weigh on the cost
constexpr std::uint64_t TIMED_MASK = 63;

/// Written by one thread, read by the report: a relaxed load and store, not a locked add
struct Counter {
    std::atomic<std::uint64_t> value{0};
    void Add(std::uint64_t amount = 1) {
        value.store(value.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
    }
    std::uint64_t Get() const {
        return value.load(std::memory_order_relaxed);
    }
};

struct Timer {
    Counter nanoseconds;
    Counter samples;
    double Average() const {
        return static_cast<double>(nanoseconds.Get()) /
               static_cast<double>(std::max<std::uint64_t>(samples.Get(), 1));
    }
};

/// Decode thread
struct DecodeStats {
    Counter emits; ///< entries queued
    Timer emit_time;
    std::array<Counter, NumBlockKinds> sent{};
};

/// Verify mode: a block is not the one of the frontend, or changed without telling the backend
void CountBlockMismatch(BlockKind kind);
void CountMissedChanges(BlockKind kind);

/// Written by the decode thread
extern DecodeStats DECODE_STATS;

/// Times 1 in 64 calls when stats are collected; a no-op otherwise.
class ScopedTimer {
public:
    ScopedTimer(Timer& timer_, std::uint64_t count) : timer{timer_} {
        if (COLLECT_STATS && (count & TIMED_MASK) == 0) [[unlikely]] {
            active = true;
            start = std::chrono::steady_clock::now();
        }
    }
    ~ScopedTimer() {
        if (active) [[unlikely]] {
            timer.samples.Add();
            timer.nanoseconds.Add(
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - start)
                                               .count()));
        }
    }

private:
    Timer& timer;
    std::chrono::steady_clock::time_point start{};
    bool active = false;
};

} // namespace VideoCommon::IR
