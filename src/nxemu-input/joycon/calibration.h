// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <vector>

#include "joycon/common_protocol.h"

class Joycon_CalibrationProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_CalibrationProtocol(std::shared_ptr<JoyconHandle> handle);

    InputDriverResult GetLeftStickCalibration(Joycon_StickCalibration & calibration);

    InputDriverResult GetRightStickCalibration(Joycon_StickCalibration & calibration);

    InputDriverResult GetImuCalibration(Joycon_MotionCalibration & calibration);

    InputDriverResult GetRingCalibration(Joycon_RingCalibration & calibration, s16 current_value);

private:
    InputDriverResult HasUserCalibration(Joycon_SpiAddress address, bool & has_user_calibration);

    u16 GetXAxisCalibrationValue(std::span<u8> block) const;

    u16 GetYAxisCalibrationValue(std::span<u8> block) const;

    void ValidateCalibration(Joycon_StickCalibration & calibration);

    void ValidateCalibration(Joycon_MotionCalibration & calibration);

    u16 ValidateValue(u16 value, u16 default_value) const;

    s16 ValidateValue(s16 value, s16 default_value) const;

    s16 m_ringDataMax = 0;
    s16 m_ringDataDefault = 0;
    s16 m_ringDataMin = 0;
};
