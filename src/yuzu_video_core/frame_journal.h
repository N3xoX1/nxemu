// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include <fmt/format.h>

namespace VideoCommon {

/// What the GPU thread spends the time of a frame on
enum class FrameTime : uint8_t {
    Drawing,  ///< All that is not below
    Game,     ///< No work from the game yet: its code, its loading, or a frame limit
    Decode,   ///< No work yet, while its commands were being decoded
    Gpu,      ///< Waiting for the GPU
    Recorder, ///< Waiting for the thread that records the host commands
    Display,  ///< Waiting for a free frame to draw to
    Shaders,
    Textures, ///< Creating or loading them
    Buffers,  ///< Creating them
    Readback, ///< Giving the guest what the GPU wrote
    Memory,   ///< Freeing GPU memory
    Stopped,  ///< Not running: a lock, or another program had the CPU
    Count,
};

/// Finds the frames that take much longer than the others, and what made them long. Only the GPU
/// thread uses it. The parts of a frame do not overlap: inside of a part, the others do not count.
class FrameJournal {
public:
    using Clock = std::chrono::steady_clock;
    using Duration = Clock::duration;

    /// Frames before the usual duration is known, and long ones in a row before it is a new one
    static constexpr uint32_t LEARNED_FRAMES = 32;
    static constexpr uint32_t NEW_PACE_FRAMES = 32;
    static constexpr double MIN_EXCESS_MS = 2.0;
    static constexpr uint32_t MAX_LINES_PER_SECOND = 4;
    static constexpr std::chrono::seconds SUMMARY_INTERVAL{30};

    void Begin(FrameTime part, Clock::time_point now) {
        if (depth++ == 0) {
            current = part;
            part_begin = now;
        }
        if (IsWait(part) && wait_depth++ == 0) {
            wait_begin = now;
        }
    }

    /// Decoding is the part of a wait for the game when its commands were already there
    void End(FrameTime part, Clock::time_point now, Duration decoding = {}) {
        if (IsWait(part) && --wait_depth == 0) {
            waited += now - std::max(wait_begin, frame_begin);
        }
        if (--depth != 0) {
            return;
        }
        const Duration spent = now - std::max(part_begin, frame_begin);
        ++calls[Index(current)];
        if (current == FrameTime::Game) {
            decoding = std::clamp(decoding, Duration{}, spent);
            parts[Index(FrameTime::Decode)] += decoding;
            parts[Index(FrameTime::Game)] += spent - decoding;
        } else {
            parts[Index(current)] += spent;
        }
    }

    /// Ends a frame. `running` is the CPU time of the thread since the last one, when known, and
    /// `recorder_shaders` how long the recording thread waited for shaders. Returns the text to
    /// log, usually empty.
    [[nodiscard]] std::string Frame(Clock::time_point now, std::optional<Duration> running,
                                    Duration recorder_shaders) {
        if (frame_begin == Clock::time_point{}) {
            Reset(now);
            started = summary_begin = second_begin = now;
            return {};
        }
        // A part can still be open: the image is composed while the thread serves a wait
        if (depth != 0) {
            parts[Index(current)] += now - std::max(part_begin, frame_begin);
            ++calls[Index(current)];
        }
        if (wait_depth != 0) {
            waited += now - std::max(wait_begin, frame_begin);
        }
        const Duration duration = now - frame_begin;
        Duration rest = duration;
        for (const Duration part : parts) {
            rest -= part;
        }
        rest = std::max(rest, Duration{});
        Duration stopped{};
        if (running) {
            stopped = std::clamp(duration - *running - waited, Duration{}, rest);
        }
        parts[Index(FrameTime::Stopped)] = stopped;
        parts[Index(FrameTime::Drawing)] = rest - stopped;

        ++frames;
        ++summary_frames;
        std::string text = IsLong(duration) ? Report(now, duration, recorder_shaders) : std::string{};
        if (text.empty() || long_in_a_row >= NEW_PACE_FRAMES) {
            Learn(duration);
        }
        if (now - summary_begin >= SUMMARY_INTERVAL) {
            const std::string summary = Summary(now);
            text += text.empty() || summary.empty() ? summary : "\n" + summary;
        }
        Reset(now);
        if (text == HIDDEN) {
            return {};
        }
        return text;
    }

private:
    static constexpr size_t COUNT = static_cast<size_t>(FrameTime::Count);
    static constexpr const char* NAMES[COUNT] = {
        "drawing",          "waiting for the game", "decoding commands", "waiting for the GPU",
        "recording",        "waiting for the display", "building shaders", "loading textures", "creating buffers",
        "reading back",     "freeing memory",       "stopped (lock or other program)"};
    /// A long frame that is counted but has no line of its own
    static constexpr const char* HIDDEN = " ";

    static constexpr size_t Index(FrameTime part) {
        return static_cast<size_t>(part);
    }
    static constexpr bool IsWait(FrameTime part) {
        return part == FrameTime::Game || part == FrameTime::Gpu || part == FrameTime::Recorder ||
               part == FrameTime::Display;
    }
    static double Ms(Duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
    }

    [[nodiscard]] bool IsLong(Duration duration) {
        const double ms = Ms(duration);
        const bool is_long = learned >= LEARNED_FRAMES && ms > usual_ms * 1.5 &&
                             ms > usual_ms + MIN_EXCESS_MS;
        long_in_a_row = is_long ? long_in_a_row + 1 : 0;
        return is_long;
    }

    void Learn(Duration duration) {
        if (long_in_a_row >= NEW_PACE_FRAMES) {
            // The game runs slower now: this is its new pace
            learned = 0;
            long_in_a_row = 0;
        }
        learned = std::min(learned + 1, LEARNED_FRAMES);
        const double weight = 1.0 / learned;
        usual_ms += (Ms(duration) - usual_ms) * weight;
        for (size_t part = 0; part < COUNT; ++part) {
            usual_parts[part] += (Ms(parts[part]) - usual_parts[part]) * weight;
        }
    }

    [[nodiscard]] std::string Report(Clock::time_point now, Duration duration,
                                     Duration recorder_shaders) {
        // What grew the most, not what took the most: a frame limit is a wait in every frame
        size_t cause = 0;
        double excess = 0.0;
        for (size_t part = 0; part < COUNT; ++part) {
            const double more = Ms(parts[part]) - usual_parts[part];
            if (more > excess) {
                excess = more;
                cause = part;
            }
        }
        // The recording thread builds shaders too, and the GPU thread ends up waiting for it
        const bool waits_for_recorder = cause == Index(FrameTime::Recorder) ||
                                        cause == Index(FrameTime::Display) ||
                                        cause == Index(FrameTime::Gpu);
        if (waits_for_recorder && Ms(recorder_shaders) > excess / 2) {
            cause = Index(FrameTime::Shaders);
        }
        ++long_frames;
        longest_ms = std::max(longest_ms, Ms(duration));
        ++causes[cause];
        lost_ms[cause] += Ms(duration) - usual_ms;

        if (now - second_begin >= std::chrono::seconds{1}) {
            second_begin = now;
            lines = 0;
        }
        if (++lines > MAX_LINES_PER_SECOND) {
            return HIDDEN;
        }
        std::string text = fmt::format(
            "Long frame {} at {:.1f} s: {:.1f} ms instead of {:.1f}. Cause: {}, {:.1f} ms more. Parts:",
            frames, std::chrono::duration<double>(now - started).count(), Ms(duration), usual_ms,
            NAMES[cause], excess);
        for (size_t part = 0; part < COUNT; ++part) {
            const double ms = Ms(parts[part]);
            if (ms < 0.05) {
                continue;
            }
            text += fmt::format(" {} {:.1f} (usually {:.1f}{}),", NAMES[part], ms, usual_parts[part],
                                calls[part] != 0 ? fmt::format(", {} times", calls[part]) : "");
        }
        if (Ms(recorder_shaders) >= 0.05) {
            text += fmt::format(" shaders the recording waited for {:.1f},", Ms(recorder_shaders));
        }
        text.back() = '.';
        return text;
    }

    [[nodiscard]] std::string Summary(Clock::time_point now) {
        std::string text;
        if (long_frames != 0) {
            text = fmt::format("Long frames: {} of {} in {:.0f} s, longest {:.1f} ms. Causes:",
                               long_frames, summary_frames,
                               std::chrono::duration<double>(now - summary_begin).count(), longest_ms);
            std::array<size_t, COUNT> order;
            for (size_t part = 0; part < COUNT; ++part) {
                order[part] = part;
            }
            std::ranges::sort(order, [this](size_t lhs, size_t rhs) {
                return lost_ms[lhs] != lost_ms[rhs] ? lost_ms[lhs] > lost_ms[rhs] : lhs < rhs;
            });
            for (const size_t part : order) {
                if (causes[part] != 0) {
                    text += fmt::format(" {} {} ({:.1f} ms lost),", NAMES[part], causes[part],
                                        lost_ms[part]);
                }
            }
            text.back() = '.';
        }
        summary_begin = now;
        summary_frames = long_frames = 0;
        longest_ms = 0.0;
        causes = {};
        lost_ms = {};
        return text;
    }

    void Reset(Clock::time_point now) {
        frame_begin = now;
        parts = {};
        calls = {};
        waited = {};
    }

    std::array<Duration, COUNT> parts{};
    std::array<uint32_t, COUNT> calls{};
    std::array<double, COUNT> usual_parts{};
    std::array<uint32_t, COUNT> causes{};
    std::array<double, COUNT> lost_ms{};
    FrameTime current{};
    uint32_t depth{};
    uint32_t wait_depth{};
    Clock::time_point part_begin{};
    Clock::time_point wait_begin{};
    Clock::time_point frame_begin{};
    Clock::time_point started{};
    Clock::time_point summary_begin{};
    Clock::time_point second_begin{};
    Duration waited{};
    double usual_ms{};
    double longest_ms{};
    uint64_t frames{};
    uint32_t learned{};
    uint32_t long_in_a_row{};
    uint32_t summary_frames{};
    uint32_t long_frames{};
    uint32_t lines{};
};

} // namespace VideoCommon
