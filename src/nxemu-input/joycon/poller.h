// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <cstdint>
#include <functional>
#include <span>

#include "joycon/joycon_types.h"

class JoyconPoller
{
public:
    JoyconPoller(Joycon_ControllerType device_type_, Joycon_StickCalibration left_stick_calibration_, Joycon_StickCalibration right_stick_calibration_, Joycon_MotionCalibration motion_calibration_);

    void SetCallbacks(const JoyconCallbacks & callbacks_);

    void ReadPassiveMode(std::span<uint8_t> buffer);

    void ReadActiveMode(std::span<uint8_t> buffer, const Joycon_MotionStatus & motion_status, const Joycon_RingStatus & ring_status);

    void ReadNfcIRMode(std::span<uint8_t> buffer, const Joycon_MotionStatus & motion_status);

    void UpdateColor(const Joycon_Color & color);
    void UpdateRing(int16_t value, const Joycon_RingStatus & ring_status);
    void UpdateAmiibo(const Joycon_TagInfo & tag_info);
    void UpdateCamera(const std::vector<uint8_t> & camera_data, Joycon_IrsResolution format);

private:
    void UpdateActiveLeftPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status);
    void UpdateActiveRightPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status);
    void UpdateActiveProPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status);

    void UpdatePassiveLeftPadInput(const Joycon_InputReportPassive & buffer);
    void UpdatePassiveRightPadInput(const Joycon_InputReportPassive & buffer);
    void UpdatePassiveProPadInput(const Joycon_InputReportPassive & buffer);

    float GetAxisValue(uint16_t raw_value, Joycon_StickAxisCalibration calibration) const;

    std::pair<float, float> GetPassiveAxisValue(Joycon_PassivePadStick raw_value) const;

    float GetAccelerometerValue(int16_t raw, const Joycon_MotionSensorCalibration & cal, Joycon_AccelerometerSensitivity sensitivity) const;

    float GetGyroValue(int16_t raw_value, const Joycon_MotionSensorCalibration & cal, Joycon_GyroSensitivity sensitivity) const;

    int16_t GetRawIMUValues(size_t sensor, size_t axis, const Joycon_InputReportActive & input) const;

    Joycon_MotionData GetMotionInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status) const;

    Joycon_ControllerType m_deviceType{};

    Joycon_StickCalibration m_leftStickCalibration{};
    Joycon_StickCalibration m_rightStickCalibration{};
    Joycon_MotionCalibration m_motionCalibration{};

    JoyconCallbacks m_callbacks{};
};
