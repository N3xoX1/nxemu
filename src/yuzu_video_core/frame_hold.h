// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>

namespace VideoCore {

// Repeat the previous picture only while a new scene lacks a substantial share of
// its draws. During play, a few missing draws are better than a frozen screen.
// The emulated frame still finishes, so internal FPS alone misses holds.
class FrameHold {
public:
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::milliseconds;

    explicit FrameHold(const char* limit = std::getenv("NXEMU_FRAME_HOLD_MS"),
                       const char* trace = std::getenv("NXEMU_FRAME_TRACE"),
                       const char* profile = std::getenv("NXEMU_HOLD_TRACE"))
        : maximum(ParseLimit(limit)), tracing(trace && trace[0] == '1'),
          profiling(profile && profile[0] == '1') {}

    void Submitted() {
        submitted = true;
    }

    bool ShouldHold(std::uint32_t total, std::uint32_t skipped, bool new_targets,
                    Clock::time_point now = Clock::now()) {
        if (new_targets) {
            last_target = now;
        }
        const bool incomplete = skipped != 0 && std::uint64_t{skipped} * 10 >= total;
        if (!incomplete) {
            incomplete_since.reset();
        } else if (!incomplete_since) {
            incomplete_since = now;
            scene_change = last_target && now - *last_target < Milliseconds{1000};
        }
        const bool eligible = submitted && incomplete_since && scene_change;
        const bool hold = eligible && now - *incomplete_since < maximum;
        // Include eligible frames after the deadline as well. This permits replay of
        // shorter and longer limits without mistaking a timeout for a completed build.
        if (profiling) {
            using namespace std::chrono;
            const long long age = eligible
                                 ? duration_cast<nanoseconds>(now - *incomplete_since).count()
                                 : -1LL;
            std::fprintf(stderr, "[NXEMU-COMPOSE] ns=%lld age_ns=%lld total=%u skipped=%u held=%d\n",
                         static_cast<long long>(duration_cast<nanoseconds>(now.time_since_epoch()).count()),
                         static_cast<long long>(age), total, skipped, static_cast<int>(hold));
        }
        if (tracing) {
            if (hold) {
                if (held_frames++ == 0) first_hold = now;
            } else if (held_frames != 0) {
                const double ms = std::chrono::duration<double, std::milli>(now - first_hold).count();
                std::fprintf(stderr, "[NXEMU-HOLD] frames=%u duration_ms=%.3f\n", held_frames, ms);
                held_frames = 0;
            }
        }
        return hold;
    }

private:
    static Milliseconds ParseLimit(const char* text) {
        constexpr Milliseconds fallback{1500};
        if (!text) return fallback;
        const std::string_view input{text};
        unsigned value{};
        const char* const end = text + input.size();
        const std::from_chars_result result = std::from_chars(text, end, value);
        if (result.ec != std::errc{} || result.ptr != end || value > 1500) return fallback;
        return Milliseconds{value};
    }

    const Milliseconds maximum;
    const bool tracing;
    const bool profiling;
    bool submitted{};
    bool scene_change{};
    std::optional<Clock::time_point> last_target;
    std::optional<Clock::time_point> incomplete_since;
    Clock::time_point first_hold{};
    unsigned held_frames{};
};

} // namespace VideoCore
