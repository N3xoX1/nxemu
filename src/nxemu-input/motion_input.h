// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_types.h"
#include "yuzu_common/quaternion.h"
#include "yuzu_common/vector_math.h"
#include <nxemu-module-spec/input.h>

class MotionInput
{
public:
    static constexpr float GYRO_THRESHOLD_LOOSE = 0.01f;
    static constexpr float GYRO_THRESHOLD_STANDARD = 0.007f;
    static constexpr float GYRO_THRESHOLD_TIGHT = 0.002f;

    static constexpr float AT_REST_THRESHOLD_RELAXED = 0.05f;
    static constexpr float AT_REST_THRESHOLD_LOOSE = 0.02f;
    static constexpr float AT_REST_THRESHOLD_STANDARD = 0.01f;
    static constexpr float AT_REST_THRESHOLD_TIGHT = 0.005f;

    static constexpr float GYRO_MAX_VALUE = 5.0f;
    static constexpr float ACCEL_MAX_VALUE = 7.0f;

    static constexpr std::size_t MOTION_CALIBRATION_SAMPLES = 300;

    explicit MotionInput();

    MotionInput(const MotionInput &) = default;
    MotionInput & operator=(const MotionInput &) = default;

    MotionInput(MotionInput &&) = default;
    MotionInput & operator=(MotionInput &&) = default;

    void SetPID(f32 new_kp, f32 new_ki, f32 new_kd);
    void SetAcceleration(const vec3f_t & acceleration);
    void SetGyroscope(const vec3f_t & gyroscope);
    void SetQuaternion(const Common::Quaternion<f32> & quaternion);
    void SetEulerAngles(const vec3f_t & euler_angles);
    void SetGyroBias(const vec3f_t & bias);
    void SetGyroThreshold(f32 threshold);

    /// Applies a modifier on top of the normal gyro threshold
    void SetUserGyroThreshold(f32 threshold);

    void EnableReset(bool reset);
    void ResetRotations();
    void ResetQuaternion();

    void UpdateRotation(u64 elapsed_time);
    void UpdateOrientation(u64 elapsed_time);

    void Calibrate();

    [[nodiscard]] std::array<vec3f_t, 3> GetOrientation() const;
    [[nodiscard]] vec3f_t GetAcceleration() const;
    [[nodiscard]] vec3f_t GetGyroscope() const;
    [[nodiscard]] vec3f_t GetGyroBias() const;
    [[nodiscard]] vec3f_t GetRotations() const;
    [[nodiscard]] Common::Quaternion<f32> GetQuaternion() const;
    [[nodiscard]] vec3f_t GetEulerAngles() const;

    [[nodiscard]] bool IsMoving(f32 sensitivity) const;
    [[nodiscard]] bool IsCalibrated(f32 sensitivity) const;

private:
    void StopCalibration();
    void ResetOrientation();
    void SetOrientationFromAccelerometer();

    // PID constants
    f32 m_kp;
    f32 m_ki;
    f32 m_kd;

    // PID errors
    Common::Vec3f m_realError;
    Common::Vec3f m_integralError;
    Common::Vec3f m_derivativeError;

    // Quaternion containing the device orientation
    Common::Quaternion<f32> m_quat;

    // Number of full rotations in each axis
    vec3f_t m_rotations;

    // Acceleration vector measurement in G force
    vec3f_t m_accel;

    // Gyroscope vector measurement in radians/s.
    vec3f_t m_gyro;

    // Vector to be subtracted from gyro measurements
    vec3f_t m_gyroBias;

    // Minimum gyro amplitude to detect if the device is moving
    f32 m_gyroThreshold = 0.0f;

    // Multiplies gyro_threshold by this value
    f32 m_userGyroThreshold = 0.0f;

    // Number of invalid sequential data
    u32 m_resetCounter = 0;

    // If the provided data is invalid the device will be autocalibrated
    bool m_resetEnabled = true;

    // Use accelerometer values to calculate position
    bool m_onlyAccelerometer = true;

    // When enabled it will aggressively adjust for gyro drift
    bool m_calibrationMode = false;

    // Used to auto disable calibration mode
    std::size_t m_calibrationCounter = 0;
};
