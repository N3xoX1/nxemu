// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>

#include "switch_hid_types.h"

// Chooses which of the vibrations a game sends to one motor reach the controller.
class VibrationFilter
{
public:
    using TimePoint = std::chrono::steady_clock::time_point;

    enum class Verdict
    {
        Send,
        Duplicate,
        TooSoon,
    };

    // With limit_rate, a change of a running vibration has to come 15 ms after the last one sent
    Verdict Check(const SwitchHid_VibrationValue & vibration, TimePoint now, bool limit_rate)
    {
        if (m_last == vibration)
        {
            return Verdict::Duplicate;
        }
        if (limit_rate && IsVibrating(m_last) && IsVibrating(vibration) && now - m_lastTime < std::chrono::milliseconds(15))
        {
            // Not kept as the last one: it is not a duplicate when the game sends it again
            return Verdict::TooSoon;
        }
        m_last = vibration;
        m_lastTime = now;
        return Verdict::Send;
    }

private:
    static bool IsVibrating(const SwitchHid_VibrationValue & vibration)
    {
        return vibration.low_amplitude != 0.0f || vibration.high_amplitude != 0.0f;
    }

    SwitchHid_VibrationValue m_last{SWITCHHID_DEFAULT_VIBRATION_VALUE};
    TimePoint m_lastTime{};
};
