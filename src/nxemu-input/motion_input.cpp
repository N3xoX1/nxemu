// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>

#include "motion_input.h"
#include "yuzu_common/math_util.h"

MotionInput::MotionInput()
{
    // Initialize PID constants with default values
    SetPID(0.3f, 0.005f, 0.0f);
    SetGyroThreshold(GYRO_THRESHOLD_STANDARD);
    ResetQuaternion();
    ResetRotations();
}

void MotionInput::SetPID(f32 new_kp, f32 new_ki, f32 new_kd)
{
    m_kp = new_kp;
    m_ki = new_ki;
    m_kd = new_kd;
}

void MotionInput::SetAcceleration(const vec3f_t & acceleration)
{
    m_accel = acceleration;

    m_accel.x = std::clamp(m_accel.x, -ACCEL_MAX_VALUE, ACCEL_MAX_VALUE);
    m_accel.y = std::clamp(m_accel.y, -ACCEL_MAX_VALUE, ACCEL_MAX_VALUE);
    m_accel.z = std::clamp(m_accel.z, -ACCEL_MAX_VALUE, ACCEL_MAX_VALUE);
}

void MotionInput::SetGyroscope(const vec3f_t & gyroscope)
{
    m_gyro.x = gyroscope.x - m_gyroBias.x;
    m_gyro.y = gyroscope.y - m_gyroBias.y;
    m_gyro.z = gyroscope.z - m_gyroBias.z;

    m_gyro.x = std::clamp(m_gyro.x, -GYRO_MAX_VALUE, GYRO_MAX_VALUE);
    m_gyro.y = std::clamp(m_gyro.y, -GYRO_MAX_VALUE, GYRO_MAX_VALUE);
    m_gyro.z = std::clamp(m_gyro.z, -GYRO_MAX_VALUE, GYRO_MAX_VALUE);

    // Auto adjust gyro_bias to minimize drift
    if (!IsMoving(AT_REST_THRESHOLD_RELAXED))
    {
        m_gyroBias.x = (m_gyroBias.x * 0.9999f) + (gyroscope.x * 0.0001f);
        m_gyroBias.y = (m_gyroBias.y * 0.9999f) + (gyroscope.y * 0.0001f);
        m_gyroBias.z = (m_gyroBias.z * 0.9999f) + (gyroscope.z * 0.0001f);
    }

    // Adjust drift when calibration mode is enabled
    if (m_calibrationMode)
    {
        m_gyroBias.x = (m_gyroBias.x * 0.99f) + (gyroscope.x * 0.01f);
        m_gyroBias.y = (m_gyroBias.y * 0.99f) + (gyroscope.y * 0.01f);
        m_gyroBias.z = (m_gyroBias.z * 0.99f) + (gyroscope.z * 0.01f);
        StopCalibration();
    }

    if (Common::Vec3f(m_gyro.x, m_gyro.y, m_gyro.z).Length() < m_gyroThreshold * m_userGyroThreshold)
    {
        m_gyro = {};
    }
    else
    {
        m_onlyAccelerometer = false;
    }
}

void MotionInput::SetQuaternion(const Common::Quaternion<f32> & quaternion)
{
    m_quat = quaternion;
}

void MotionInput::SetEulerAngles(const vec3f_t & euler_angles)
{
    const float cr = std::cos(euler_angles.x * 0.5f);
    const float sr = std::sin(euler_angles.x * 0.5f);
    const float cp = std::cos(euler_angles.y * 0.5f);
    const float sp = std::sin(euler_angles.y * 0.5f);
    const float cy = std::cos(euler_angles.z * 0.5f);
    const float sy = std::sin(euler_angles.z * 0.5f);

    m_quat.w = cr * cp * cy + sr * sp * sy;
    m_quat.xyz.x = sr * cp * cy - cr * sp * sy;
    m_quat.xyz.y = cr * sp * cy + sr * cp * sy;
    m_quat.xyz.z = cr * cp * sy - sr * sp * cy;
}

void MotionInput::SetGyroBias(const vec3f_t & bias)
{
    m_gyroBias = bias;
}

void MotionInput::SetGyroThreshold(f32 threshold)
{
    m_gyroThreshold = threshold;
}

void MotionInput::SetUserGyroThreshold(f32 threshold)
{
    m_userGyroThreshold = threshold / GYRO_THRESHOLD_STANDARD;
}

void MotionInput::EnableReset(bool reset)
{
    m_resetEnabled = reset;
}

void MotionInput::ResetRotations()
{
    m_rotations = {};
}

void MotionInput::ResetQuaternion()
{
    m_quat = {{0.0f, 0.0f, -1.0f}, 0.0f};
}

bool MotionInput::IsMoving(f32 sensitivity) const
{
    if (Common::Vec3f(m_gyro.x, m_gyro.y, m_gyro.z).Length() >= sensitivity)
    {
        return true;
    }
    float accelLen = Common::Vec3f(m_accel.x, m_accel.y, m_accel.z).Length();
    return accelLen <= 0.9f || accelLen >= 1.1f;
}

bool MotionInput::IsCalibrated(f32 sensitivity) const
{
    return m_realError.Length() < sensitivity;
}

void MotionInput::UpdateRotation(u64 elapsed_time)
{
    const f32 sample_period = static_cast<f32>(elapsed_time) / 1000000.0f;
    if (sample_period > 0.1f)
    {
        return;
    }
    m_rotations.x += m_gyro.x * sample_period;
    m_rotations.y += m_gyro.y * sample_period;
    m_rotations.z += m_gyro.z * sample_period;
}

void MotionInput::Calibrate()
{
    m_calibrationMode = true;
    m_calibrationCounter = 0;
}

void MotionInput::StopCalibration()
{
    if (m_calibrationCounter++ > MOTION_CALIBRATION_SAMPLES)
    {
        m_calibrationMode = false;
        ResetQuaternion();
        ResetRotations();
    }
}

// Based on Madgwick's implementation of Mayhony's AHRS algorithm.
// https://github.com/xioTechnologies/Open-Source-AHRS-With-x-IMU/blob/master/x-IMU%20IMU%20and%20AHRS%20Algorithms/x-IMU%20IMU%20and%20AHRS%20Algorithms/AHRS/MahonyAHRS.cs
void MotionInput::UpdateOrientation(u64 elapsed_time)
{
    if (!IsCalibrated(0.1f))
    {
        ResetOrientation();
    }
    // Short name local variable for readability
    f32 q1 = m_quat.w;
    f32 q2 = m_quat.xyz[0];
    f32 q3 = m_quat.xyz[1];
    f32 q4 = m_quat.xyz[2];
    const f32 sample_period = static_cast<f32>(elapsed_time) / 1000000.0f;

    // Ignore invalid elapsed time
    if (sample_period > 0.1f)
    {
        return;
    }

    const Common::Vec3f normal_accel = Common::Vec3f(m_accel.x, m_accel.y, m_accel.z).Normalized();
    vec3f_t rad_gyro;
    rad_gyro.x = m_gyro.x * Common::PI * 2;
    rad_gyro.y = m_gyro.y * Common::PI * 2;
    rad_gyro.z = m_gyro.z * Common::PI * 2;
    const f32 swap = rad_gyro.x;
    rad_gyro.x = rad_gyro.y;
    rad_gyro.y = -swap;
    rad_gyro.z = -rad_gyro.z;

    // Clear gyro values if there is no gyro present
    if (m_onlyAccelerometer)
    {
        rad_gyro.x = 0;
        rad_gyro.y = 0;
        rad_gyro.z = 0;
    }

    // Ignore drift correction if acceleration is not reliable
    const float accel_length = Common::Vec3f(m_accel.x, m_accel.y, m_accel.z).Length();
    if (accel_length >= 0.75f && accel_length <= 1.25f)
    {
        const f32 ax = -normal_accel.x;
        const f32 ay = normal_accel.y;
        const f32 az = -normal_accel.z;

        // Estimated direction of gravity
        const f32 vx = 2.0f * (q2 * q4 - q1 * q3);
        const f32 vy = 2.0f * (q1 * q2 + q3 * q4);
        const f32 vz = q1 * q1 - q2 * q2 - q3 * q3 + q4 * q4;

        // Error is cross product between estimated direction and measured direction of gravity
        const Common::Vec3f new_real_error = {
            az * vx - ax * vz,
            ay * vz - az * vy,
            ax * vy - ay * vx,
        };

        m_derivativeError = new_real_error - m_realError;
        m_realError = new_real_error;

        // Prevent integral windup
        if (m_ki != 0.0f && !IsCalibrated(0.05f))
        {
            m_integralError += m_realError;
        }
        else
        {
            m_integralError = {};
        }

        // Apply feedback terms
        if (!m_onlyAccelerometer)
        {
            rad_gyro.x += m_kp * m_realError.x;
            rad_gyro.y += m_kp * m_realError.y;
            rad_gyro.z += m_kp * m_realError.z;
            rad_gyro.x += m_ki * m_integralError.x;
            rad_gyro.y += m_ki * m_integralError.y;
            rad_gyro.z += m_ki * m_integralError.z;
            rad_gyro.x += m_kd * m_derivativeError.x;
            rad_gyro.y += m_kd * m_derivativeError.y;
            rad_gyro.z += m_kd * m_derivativeError.z;
        }
        else
        {
            // Give more weight to accelerometer values to compensate for the lack of gyro
            rad_gyro.x += 35.0f * m_kp * m_realError.x;
            rad_gyro.y += 35.0f * m_kp * m_realError.y;
            rad_gyro.z += 35.0f * m_kp * m_realError.z;
            rad_gyro.x += 10.0f * m_ki * m_integralError.x;
            rad_gyro.y += 10.0f * m_ki * m_integralError.y;
            rad_gyro.z += 10.0f * m_ki * m_integralError.z;
            rad_gyro.x += 10.0f * m_kd * m_derivativeError.x;
            rad_gyro.y += 10.0f * m_kd * m_derivativeError.y;
            rad_gyro.z += 10.0f * m_kd * m_derivativeError.z;

            // Emulate gyro values for games that need them
            m_gyro.x = -rad_gyro.y;
            m_gyro.y = rad_gyro.x;
            m_gyro.z = -rad_gyro.z;
            UpdateRotation(elapsed_time);
        }
    }

    const f32 gx = rad_gyro.y;
    const f32 gy = rad_gyro.x;
    const f32 gz = rad_gyro.z;

    // Integrate rate of change of quaternion
    const f32 pa = q2;
    const f32 pb = q3;
    const f32 pc = q4;
    q1 = q1 + (-q2 * gx - q3 * gy - q4 * gz) * (0.5f * sample_period);
    q2 = pa + (q1 * gx + pb * gz - pc * gy) * (0.5f * sample_period);
    q3 = pb + (q1 * gy - pa * gz + pc * gx) * (0.5f * sample_period);
    q4 = pc + (q1 * gz + pa * gy - pb * gx) * (0.5f * sample_period);

    m_quat.w = q1;
    m_quat.xyz[0] = q2;
    m_quat.xyz[1] = q3;
    m_quat.xyz[2] = q4;
    m_quat = m_quat.Normalized();
}

std::array<vec3f_t, 3> MotionInput::GetOrientation() const
{
    const Common::Quaternion<float> quad{
        .xyz = {-m_quat.xyz[1], -m_quat.xyz[0], -m_quat.w},
        .w = -m_quat.xyz[2],
    };
    const std::array<float, 16> matrix4x4 = quad.ToMatrix();

    return {vec3f_t(matrix4x4[0], matrix4x4[1], -matrix4x4[2]),
            vec3f_t(matrix4x4[4], matrix4x4[5], -matrix4x4[6]),
            vec3f_t(-matrix4x4[8], -matrix4x4[9], matrix4x4[10])};
}

vec3f_t MotionInput::GetAcceleration() const
{
    return m_accel;
}

vec3f_t MotionInput::GetGyroscope() const
{
    return m_gyro;
}

vec3f_t MotionInput::GetGyroBias() const
{
    return m_gyroBias;
}

Common::Quaternion<f32> MotionInput::GetQuaternion() const
{
    return m_quat;
}

vec3f_t MotionInput::GetRotations() const
{
    return m_rotations;
}

vec3f_t MotionInput::GetEulerAngles() const
{
    // roll (x-axis rotation)
    const float sinr_cosp = 2 * (m_quat.w * m_quat.xyz.x + m_quat.xyz.y * m_quat.xyz.z);
    const float cosr_cosp = 1 - 2 * (m_quat.xyz.x * m_quat.xyz.x + m_quat.xyz.y * m_quat.xyz.y);

    // pitch (y-axis rotation)
    const float sinp = std::sqrt(1 + 2 * (m_quat.w * m_quat.xyz.y - m_quat.xyz.x * m_quat.xyz.z));
    const float cosp = std::sqrt(1 - 2 * (m_quat.w * m_quat.xyz.y - m_quat.xyz.x * m_quat.xyz.z));

    // yaw (z-axis rotation)
    const float siny_cosp = 2 * (m_quat.w * m_quat.xyz.z + m_quat.xyz.x * m_quat.xyz.y);
    const float cosy_cosp = 1 - 2 * (m_quat.xyz.y * m_quat.xyz.y + m_quat.xyz.z * m_quat.xyz.z);

    return {
        std::atan2(sinr_cosp, cosr_cosp),
        2 * std::atan2(sinp, cosp) - Common::PI / 2,
        std::atan2(siny_cosp, cosy_cosp),
    };
}

void MotionInput::ResetOrientation()
{
    if (!m_resetEnabled || m_onlyAccelerometer)
    {
        return;
    }
    if (!IsMoving(AT_REST_THRESHOLD_RELAXED) && m_accel.z <= -0.9f)
    {
        ++m_resetCounter;
        if (m_resetCounter > 900)
        {
            m_quat.w = 0;
            m_quat.xyz[0] = 0;
            m_quat.xyz[1] = 0;
            m_quat.xyz[2] = -1;
            SetOrientationFromAccelerometer();
            m_integralError = {};
            m_resetCounter = 0;
        }
    }
    else
    {
        m_resetCounter = 0;
    }
}

void MotionInput::SetOrientationFromAccelerometer()
{
    int iterations = 0;
    const f32 sample_period = 0.015f;

    const Common::Vec3f normal_accel = Common::Vec3f(m_accel.x, m_accel.y, m_accel.z).Normalized();

    while (!IsCalibrated(0.01f) && ++iterations < 100)
    {
        // Short name local variable for readability
        f32 q1 = m_quat.w;
        f32 q2 = m_quat.xyz[0];
        f32 q3 = m_quat.xyz[1];
        f32 q4 = m_quat.xyz[2];

        Common::Vec3f rad_gyro;
        const f32 ax = -normal_accel.x;
        const f32 ay = normal_accel.y;
        const f32 az = -normal_accel.z;

        // Estimated direction of gravity
        const f32 vx = 2.0f * (q2 * q4 - q1 * q3);
        const f32 vy = 2.0f * (q1 * q2 + q3 * q4);
        const f32 vz = q1 * q1 - q2 * q2 - q3 * q3 + q4 * q4;

        // Error is cross product between estimated direction and measured direction of gravity
        const Common::Vec3f new_real_error = {
            az * vx - ax * vz,
            ay * vz - az * vy,
            ax * vy - ay * vx,
        };

        m_derivativeError = new_real_error - m_realError;
        m_realError = new_real_error;

        rad_gyro += 10.0f * m_kp * m_realError;
        rad_gyro += 5.0f * m_ki * m_integralError;
        rad_gyro += 10.0f * m_kd * m_derivativeError;

        const f32 gx = rad_gyro.y;
        const f32 gy = rad_gyro.x;
        const f32 gz = rad_gyro.z;

        // Integrate rate of change of quaternion
        const f32 pa = q2;
        const f32 pb = q3;
        const f32 pc = q4;
        q1 = q1 + (-q2 * gx - q3 * gy - q4 * gz) * (0.5f * sample_period);
        q2 = pa + (q1 * gx + pb * gz - pc * gy) * (0.5f * sample_period);
        q3 = pb + (q1 * gy - pa * gz + pc * gx) * (0.5f * sample_period);
        q4 = pc + (q1 * gz + pa * gy - pb * gx) * (0.5f * sample_period);

        m_quat.w = q1;
        m_quat.xyz[0] = q2;
        m_quat.xyz[1] = q3;
        m_quat.xyz[2] = q4;
        m_quat = m_quat.Normalized();
    }
}
