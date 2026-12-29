// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <optional>

#include <cstdint>

namespace VideoCommon {

/// A scene that just loaded compiles many pipelines at once, and its first frames miss many draws.
/// Those frames are not shown: the screen keeps the previous frame, often the transition, while
/// emulation goes on. During play, a few missing draws are better than a frozen screen, so frames
/// are held only right after a scene change, and never for long.
class IncompleteFrameHold {
public:
    using Clock = std::chrono::steady_clock;

    /// Called once per frame. True when the frame must not be shown.
    template <typename FrameDraws>
    [[nodiscard]] bool Hold(const FrameDraws& draws, Clock::time_point now = Clock::now()) {
        if (draws.new_render_targets) {
            last_new_render_target = now;
        }
        const bool incomplete =
            draws.skipped > 0 && draws.skipped * 100 >= draws.total * INCOMPLETE_PERCENT;
        if (!incomplete) {
            incomplete_since.reset();
        } else if (!incomplete_since) {
            incomplete_since = now;
            hold = last_new_render_target && now - *last_new_render_target < SCENE_CHANGE_WINDOW;
        }
        if (incomplete && hold && presented_once && now - *incomplete_since < MAX_HOLD) {
            return true;
        }
        presented_once = true;
        return false;
    }

private:
    static constexpr std::chrono::milliseconds SCENE_CHANGE_WINDOW{1000};
    static constexpr std::chrono::milliseconds MAX_HOLD{1500};
    static constexpr uint32_t INCOMPLETE_PERCENT = 10;

    /// Start of the run of frames missing draws whose pipelines are still compiling
    std::optional<Clock::time_point> incomplete_since;
    /// Last time an image was drawn to for the first time, which marks a scene change
    std::optional<Clock::time_point> last_new_render_target;
    bool hold{};
    bool presented_once{};
};

} // namespace VideoCommon
