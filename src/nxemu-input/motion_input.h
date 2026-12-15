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

    Common::Quaternion<f32> m_quat;
    vec3f_t m_rotations;
    // G
    vec3f_t m_accel;
    // Full rotations per second
    vec3f_t m_gyro;
    vec3f_t m_gyroBias;
    f32 m_gyroThreshold = 0.0f;
    f32 m_userGyroThreshold = 0.0f;
    u32 m_resetCounter = 0;
    bool m_resetEnabled = true;
    bool m_onlyAccelerometer = true;
    bool m_calibrationMode = false;
    std::size_t m_calibrationCounter = 0;
};
