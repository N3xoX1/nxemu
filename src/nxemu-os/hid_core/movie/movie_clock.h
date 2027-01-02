// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace Core::HID::Movie
{

// Without a new frame for this long, a movie goes on in idle steps.
constexpr std::chrono::milliseconds IdleStep{100};

// The time that a game reads in a movie with a fixed clock. It only moves at the end of a frame, by
// what the frame lasts on the display, so it does not depend on the speed of the emulator.
//
// It also moves with the idle steps, or a game that waits for a time before its next frame would
// never show it. A replay does not take as many of them as the recording. It keeps to the time of the
// recording, which has the number of steps before each frame.
class MovieClock
{
public:
    // What a save state has to keep: the clock can be past the last frame, by the idle steps since then.
    struct State
    {
        std::chrono::nanoseconds now{};
        std::chrono::nanoseconds last_frame{};  // as in the recording
        std::chrono::nanoseconds frame_start{}; // later than that when the game has needed more steps

        bool operator==(const State &) const = default;
    };

    static State At(std::chrono::nanoseconds time) { return {time, time, time}; }

    std::chrono::nanoseconds Now() const { return m_state.now; }
    const State & Get() const { return m_state; }
    void Set(const State & state) { m_state = state; }

    // The display shows the frame for a number of refreshes, after so many idle steps.
    void EndFrame(uint32_t refreshes, uint32_t idle_steps)
    {
        m_state.last_frame += refreshes * Refresh + idle_steps * IdleStep;
        m_state.now = std::max(m_state.now, m_state.last_frame);
        m_state.frame_start = m_state.now;
    }

    void Idle(uint32_t steps) { m_state.now = std::max(m_state.now, m_state.last_frame + steps * IdleStep); }

    // In a replay, with the number of steps that the recording has before the next frame. The clock
    // waits there for the host. After that it is the game that waits for a time: a wait can end up
    // before another frame than in the recording.
    void Idle(uint32_t steps, uint32_t recorded)
    {
        Idle(std::min(steps, recorded));
        if (steps > recorded + Patience)
        {
            m_state.now = std::max(m_state.frame_start, m_state.last_frame + recorded * IdleStep) + (steps - recorded - Patience) * IdleStep;
        }
    }

private:
    static constexpr std::chrono::nanoseconds Refresh{16'666'667};
    static constexpr uint32_t Patience = 20;

    State m_state;
};

} // namespace Core::HID::Movie
