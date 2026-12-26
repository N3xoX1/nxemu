// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <cstdint>
#include <vector>

#include "joycon/common_protocol.h"

class Joycon_CalibrationProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_CalibrationProtocol(std::shared_ptr<JoyconHandle> handle);

    InputDriverResult GetLeftStickCalibration(Joycon_StickCalibration & calibration);

    InputDriverResult GetRightStickCalibration(Joycon_StickCalibration & calibration);

    InputDriverResult GetImuCalibration(Joycon_MotionCalibration & calibration);

    InputDriverResult GetRingCalibration(Joycon_RingCalibration & calibration, int16_t current_value);

private:
    InputDriverResult HasUserCalibration(Joycon_SpiAddress address, bool & has_user_calibration);

    uint16_t GetXAxisCalibrationValue(std::span<uint8_t> block) const;

    uint16_t GetYAxisCalibrationValue(std::span<uint8_t> block) const;

    void ValidateCalibration(Joycon_StickCalibration & calibration);

    void ValidateCalibration(Joycon_MotionCalibration & calibration);

    uint16_t ValidateValue(uint16_t value, uint16_t default_value) const;

    int16_t ValidateValue(int16_t value, int16_t default_value) const;

    int16_t m_ringDataMax = 0;
    int16_t m_ringDataDefault = 0;
    int16_t m_ringDataMin = 0;
};
