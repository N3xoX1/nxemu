// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <functional>
#include <span>

#include "joycon/joycon_types.h"

// Handles input packages and triggers the corresponding input events
class JoyconPoller
{
public:
    JoyconPoller(Joycon_ControllerType device_type_, Joycon_JoyStickCalibration left_stick_calibration_, Joycon_JoyStickCalibration right_stick_calibration_, Joycon_MotionCalibration motion_calibration_);

    void SetCallbacks(const JoyconCallbacks & callbacks_);

    /// Handles data from passive packages
    void ReadPassiveMode(std::span<u8> buffer);

    /// Handles data from active packages
    void ReadActiveMode(std::span<u8> buffer, const Joycon_MotionStatus & motion_status, const Joycon_RingStatus & ring_status);

    /// Handles data from nfc or ir packages
    void ReadNfcIRMode(std::span<u8> buffer, const Joycon_MotionStatus & motion_status);

    void UpdateColor(const Joycon_Color & color);
    void UpdateRing(s16 value, const Joycon_RingStatus & ring_status);
    void UpdateAmiibo(const Joycon_TagInfo & tag_info);
    void UpdateCamera(const std::vector<u8> & camera_data, Joycon_IrsResolution format);

private:
    void UpdateActiveLeftPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status);
    void UpdateActiveRightPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status);
    void UpdateActiveProPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status);

    void UpdatePassiveLeftPadInput(const Joycon_InputReportPassive & buffer);
    void UpdatePassiveRightPadInput(const Joycon_InputReportPassive & buffer);
    void UpdatePassiveProPadInput(const Joycon_InputReportPassive & buffer);

    /// Returns a calibrated joystick axis from raw axis data
    f32 GetAxisValue(u16 raw_value, Joycon_JoyStickAxisCalibration calibration) const;

    /// Returns a digital joystick axis from passive axis data
    std::pair<f32, f32> GetPassiveAxisValue(Joycon_PassivePadStick raw_value) const;

    /// Returns a calibrated accelerometer axis from raw motion data
    f32 GetAccelerometerValue(s16 raw, const Joycon_MotionSensorCalibration & cal, Joycon_AccelerometerSensitivity sensitivity) const;

    /// Returns a calibrated gyro axis from raw motion data
    f32 GetGyroValue(s16 raw_value, const Joycon_MotionSensorCalibration & cal, Joycon_GyroSensitivity sensitivity) const;

    /// Returns a raw motion value from a buffer
    s16 GetRawIMUValues(size_t sensor, size_t axis, const Joycon_InputReportActive & input) const;

    /// Returns motion data from a buffer
    Joycon_MotionData GetMotionInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status) const;

    Joycon_ControllerType device_type{};

    // Device calibration
    Joycon_JoyStickCalibration left_stick_calibration{};
    Joycon_JoyStickCalibration right_stick_calibration{};
    Joycon_MotionCalibration motion_calibration{};

    JoyconCallbacks callbacks{};
};
