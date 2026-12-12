// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/poller.h"
#include "yuzu_common/logging/log.h"

JoyconPoller::JoyconPoller(Joycon_ControllerType device_type_, Joycon_StickCalibration left_stick_calibration_, Joycon_StickCalibration right_stick_calibration_, Joycon_MotionCalibration motion_calibration_) :
    m_deviceType{device_type_},
    m_leftStickCalibration{left_stick_calibration_},
    m_rightStickCalibration{right_stick_calibration_},
    m_motionCalibration{motion_calibration_}
{
}

void JoyconPoller::SetCallbacks(const JoyconCallbacks & callbacks_)
{
    m_callbacks = std::move(callbacks_);
}

void JoyconPoller::ReadActiveMode(std::span<u8> buffer, const Joycon_MotionStatus & motion_status, const Joycon_RingStatus & ring_status)
{
    Joycon_InputReportActive data{};
    memcpy(&data, buffer.data(), sizeof(Joycon_InputReportActive));

    switch (m_deviceType)
    {
    case Joycon_ControllerType::Left:
        UpdateActiveLeftPadInput(data, motion_status);
        break;
    case Joycon_ControllerType::Right:
        UpdateActiveRightPadInput(data, motion_status);
        break;
    case Joycon_ControllerType::Pro:
        UpdateActiveProPadInput(data, motion_status);
        break;
    default:
        break;
    }

    if (ring_status.is_enabled)
    {
        UpdateRing(data.ring_input, ring_status);
    }

    m_callbacks.on_battery_data(data.battery_status);
}

void JoyconPoller::ReadPassiveMode(std::span<u8> buffer)
{
    Joycon_InputReportPassive data{};
    memcpy(&data, buffer.data(), sizeof(Joycon_InputReportPassive));

    switch (m_deviceType)
    {
    case Joycon_ControllerType::Left:
        UpdatePassiveLeftPadInput(data);
        break;
    case Joycon_ControllerType::Right:
        UpdatePassiveRightPadInput(data);
        break;
    case Joycon_ControllerType::Pro:
        UpdatePassiveProPadInput(data);
        break;
    default:
        break;
    }
}

void JoyconPoller::ReadNfcIRMode(std::span<u8> buffer, const Joycon_MotionStatus & motion_status)
{
    // This mode is compatible with the active mode
    ReadActiveMode(buffer, motion_status, {});
}

void JoyconPoller::UpdateColor(const Joycon_Color & color)
{
    m_callbacks.on_color_data(color);
}

void JoyconPoller::UpdateAmiibo(const Joycon_TagInfo & tag_info)
{
    m_callbacks.on_amiibo_data(tag_info);
}

void JoyconPoller::UpdateCamera(const std::vector<u8> & camera_data, Joycon_IrsResolution format)
{
    m_callbacks.on_camera_data(camera_data, format);
}

void JoyconPoller::UpdateRing(s16 value, const Joycon_RingStatus & ring_status)
{
    float normalized_value = static_cast<float>(value - ring_status.default_value);
    if (normalized_value > 0)
    {
        normalized_value = normalized_value / static_cast<float>(ring_status.max_value - ring_status.default_value);
    }
    if (normalized_value < 0)
    {
        normalized_value = normalized_value / static_cast<float>(ring_status.default_value - ring_status.min_value);
    }
    m_callbacks.on_ring_data(normalized_value);
}

void JoyconPoller::UpdateActiveLeftPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status)
{
    static constexpr std::array<Joycon_PadButton, 11> JOYCON_LEFT_BUTTONS{
        Joycon_PadButton::Down,
        Joycon_PadButton::Up,
        Joycon_PadButton::Right,
        Joycon_PadButton::Left,
        Joycon_PadButton::LeftSL,
        Joycon_PadButton::LeftSR,
        Joycon_PadButton::L,
        Joycon_PadButton::ZL,
        Joycon_PadButton::Minus,
        Joycon_PadButton::Capture,
        Joycon_PadButton::StickL,
    };

    const u32 raw_button = static_cast<u32>(input.button_input[2] | ((input.button_input[1] & 0b00101001) << 16));
    for (std::size_t i = 0; i < JOYCON_LEFT_BUTTONS.size(); ++i)
    {
        const bool button_status = (raw_button & static_cast<u32>(JOYCON_LEFT_BUTTONS[i])) != 0;
        const int button = static_cast<int>(JOYCON_LEFT_BUTTONS[i]);
        m_callbacks.on_button_data(button, button_status);
    }

    const u16 raw_left_axis_x = static_cast<u16>(input.left_stick_state[0] | ((input.left_stick_state[1] & 0xf) << 8));
    const u16 raw_left_axis_y = static_cast<u16>((input.left_stick_state[1] >> 4) | (input.left_stick_state[2] << 4));
    const f32 left_axis_x = GetAxisValue(raw_left_axis_x, m_leftStickCalibration.x);
    const f32 left_axis_y = GetAxisValue(raw_left_axis_y, m_leftStickCalibration.y);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickX), left_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickY), left_axis_y);

    if (motion_status.is_enabled)
    {
        Joycon_MotionData left_motion = GetMotionInput(input, motion_status);
        // Rotate motion axis to the correct direction
        left_motion.accel_y = -left_motion.accel_y;
        left_motion.accel_z = -left_motion.accel_z;
        left_motion.gyro_x = -left_motion.gyro_x;
        m_callbacks.on_motion_data(static_cast<int>(Joycon_PadMotion::LeftMotion), left_motion);
    }
}

void JoyconPoller::UpdateActiveRightPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status)
{
    static constexpr std::array<Joycon_PadButton, 11> JOYCON_RIGHT_BUTTONS{
        Joycon_PadButton::Y,
        Joycon_PadButton::X,
        Joycon_PadButton::B,
        Joycon_PadButton::A,
        Joycon_PadButton::RightSL,
        Joycon_PadButton::RightSR,
        Joycon_PadButton::R,
        Joycon_PadButton::ZR,
        Joycon_PadButton::Plus,
        Joycon_PadButton::Home,
        Joycon_PadButton::StickR,
    };

    const u32 raw_button = static_cast<u32>((input.button_input[0] << 8) | (input.button_input[1] << 16));
    for (std::size_t i = 0; i < JOYCON_RIGHT_BUTTONS.size(); ++i)
    {
        const bool button_status = (raw_button & static_cast<u32>(JOYCON_RIGHT_BUTTONS[i])) != 0;
        const int button = static_cast<int>(JOYCON_RIGHT_BUTTONS[i]);
        m_callbacks.on_button_data(button, button_status);
    }

    const u16 raw_right_axis_x = static_cast<u16>(input.right_stick_state[0] | ((input.right_stick_state[1] & 0xf) << 8));
    const u16 raw_right_axis_y = static_cast<u16>((input.right_stick_state[1] >> 4) | (input.right_stick_state[2] << 4));
    const f32 right_axis_x = GetAxisValue(raw_right_axis_x, m_rightStickCalibration.x);
    const f32 right_axis_y = GetAxisValue(raw_right_axis_y, m_rightStickCalibration.y);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickX), right_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickY), right_axis_y);

    if (motion_status.is_enabled)
    {
        Joycon_MotionData right_motion = GetMotionInput(input, motion_status);
        // Rotate motion axis to the correct direction
        right_motion.accel_x = -right_motion.accel_x;
        right_motion.accel_y = -right_motion.accel_y;
        right_motion.gyro_z = -right_motion.gyro_z;
        m_callbacks.on_motion_data(static_cast<int>(Joycon_PadMotion::RightMotion), right_motion);
    }
}

void JoyconPoller::UpdateActiveProPadInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status)
{
    static constexpr std::array<Joycon_PadButton, 18> JOYCON_PRO_BUTTONS{
        Joycon_PadButton::Down,
        Joycon_PadButton::Up,
        Joycon_PadButton::Right,
        Joycon_PadButton::Left,
        Joycon_PadButton::L,
        Joycon_PadButton::ZL,
        Joycon_PadButton::Minus,
        Joycon_PadButton::Capture,
        Joycon_PadButton::Y,
        Joycon_PadButton::X,
        Joycon_PadButton::B,
        Joycon_PadButton::A,
        Joycon_PadButton::R,
        Joycon_PadButton::ZR,
        Joycon_PadButton::Plus,
        Joycon_PadButton::Home,
        Joycon_PadButton::StickL,
        Joycon_PadButton::StickR,
    };

    const u32 raw_button = static_cast<u32>(input.button_input[2] | (input.button_input[0] << 8) | (input.button_input[1] << 16));
    for (std::size_t i = 0; i < JOYCON_PRO_BUTTONS.size(); ++i)
    {
        const bool button_status = (raw_button & static_cast<u32>(JOYCON_PRO_BUTTONS[i])) != 0;
        const int button = static_cast<int>(JOYCON_PRO_BUTTONS[i]);
        m_callbacks.on_button_data(button, button_status);
    }

    const u16 raw_left_axis_x = static_cast<u16>(input.left_stick_state[0] | ((input.left_stick_state[1] & 0xf) << 8));
    const u16 raw_left_axis_y = static_cast<u16>((input.left_stick_state[1] >> 4) | (input.left_stick_state[2] << 4));
    const u16 raw_right_axis_x = static_cast<u16>(input.right_stick_state[0] | ((input.right_stick_state[1] & 0xf) << 8));
    const u16 raw_right_axis_y = static_cast<u16>((input.right_stick_state[1] >> 4) | (input.right_stick_state[2] << 4));

    const f32 left_axis_x = GetAxisValue(raw_left_axis_x, m_leftStickCalibration.x);
    const f32 left_axis_y = GetAxisValue(raw_left_axis_y, m_leftStickCalibration.y);
    const f32 right_axis_x = GetAxisValue(raw_right_axis_x, m_rightStickCalibration.x);
    const f32 right_axis_y = GetAxisValue(raw_right_axis_y, m_rightStickCalibration.y);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickX), left_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickY), left_axis_y);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickX), right_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickY), right_axis_y);

    if (motion_status.is_enabled)
    {
        Joycon_MotionData pro_motion = GetMotionInput(input, motion_status);
        pro_motion.gyro_x = -pro_motion.gyro_x;
        pro_motion.accel_y = -pro_motion.accel_y;
        pro_motion.accel_z = -pro_motion.accel_z;
        m_callbacks.on_motion_data(static_cast<int>(Joycon_PadMotion::LeftMotion), pro_motion);
        m_callbacks.on_motion_data(static_cast<int>(Joycon_PadMotion::RightMotion), pro_motion);
    }
}

void JoyconPoller::UpdatePassiveLeftPadInput(const Joycon_InputReportPassive & input)
{
    static constexpr std::array<Joycon_PassivePadButton, 11> JOYCON_PASSIVE_LEFT_BUTTONS{
        Joycon_PassivePadButton::Down_A,
        Joycon_PassivePadButton::Right_X,
        Joycon_PassivePadButton::Left_B,
        Joycon_PassivePadButton::Up_Y,
        Joycon_PassivePadButton::SL,
        Joycon_PassivePadButton::SR,
        Joycon_PassivePadButton::L_R,
        Joycon_PassivePadButton::ZL_ZR,
        Joycon_PassivePadButton::Minus,
        Joycon_PassivePadButton::Capture,
        Joycon_PassivePadButton::StickL,
    };

    for (Joycon_PassivePadButton left_button : JOYCON_PASSIVE_LEFT_BUTTONS)
    {
        const bool button_status = (input.button_input & static_cast<u32>(left_button)) != 0;
        const int button = static_cast<int>(left_button);
        m_callbacks.on_button_data(button, button_status);
    }

    const auto [left_axis_x, left_axis_y] = GetPassiveAxisValue(static_cast<Joycon_PassivePadStick>(input.stick_state));
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickX), left_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickY), left_axis_y);
}

void JoyconPoller::UpdatePassiveRightPadInput(const Joycon_InputReportPassive & input)
{
    static constexpr std::array<Joycon_PassivePadButton, 11> JOYCON_PASSIVE_RIGHT_BUTTONS{
        Joycon_PassivePadButton::Down_A,
        Joycon_PassivePadButton::Right_X,
        Joycon_PassivePadButton::Left_B,
        Joycon_PassivePadButton::Up_Y,
        Joycon_PassivePadButton::SL,
        Joycon_PassivePadButton::SR,
        Joycon_PassivePadButton::L_R,
        Joycon_PassivePadButton::ZL_ZR,
        Joycon_PassivePadButton::Plus,
        Joycon_PassivePadButton::Home,
        Joycon_PassivePadButton::StickR,
    };

    for (Joycon_PassivePadButton right_button : JOYCON_PASSIVE_RIGHT_BUTTONS)
    {
        const bool button_status = (input.button_input & static_cast<u32>(right_button)) != 0;
        const int button = static_cast<int>(right_button);
        m_callbacks.on_button_data(button, button_status);
    }

    const auto [right_axis_x, right_axis_y] = GetPassiveAxisValue(static_cast<Joycon_PassivePadStick>(input.stick_state));
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickX), right_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickY), right_axis_y);
}

void JoyconPoller::UpdatePassiveProPadInput(const Joycon_InputReportPassive & input)
{
    static constexpr std::array<Joycon_PassivePadButton, 14> JOYCON_PASSIVE_PRO_BUTTONS{
        Joycon_PassivePadButton::Down_A,
        Joycon_PassivePadButton::Right_X,
        Joycon_PassivePadButton::Left_B,
        Joycon_PassivePadButton::Up_Y,
        Joycon_PassivePadButton::SL,
        Joycon_PassivePadButton::SR,
        Joycon_PassivePadButton::L_R,
        Joycon_PassivePadButton::ZL_ZR,
        Joycon_PassivePadButton::Minus,
        Joycon_PassivePadButton::Plus,
        Joycon_PassivePadButton::Capture,
        Joycon_PassivePadButton::Home,
        Joycon_PassivePadButton::StickL,
        Joycon_PassivePadButton::StickR,
    };

    for (Joycon_PassivePadButton pro_button : JOYCON_PASSIVE_PRO_BUTTONS)
    {
        const bool button_status = (input.button_input & static_cast<u32>(pro_button)) != 0;
        const int button = static_cast<int>(pro_button);
        m_callbacks.on_button_data(button, button_status);
    }

    const auto [left_axis_x, left_axis_y] = GetPassiveAxisValue(static_cast<Joycon_PassivePadStick>(input.stick_state & 0xf));
    const auto [right_axis_x, right_axis_y] = GetPassiveAxisValue(static_cast<Joycon_PassivePadStick>(input.stick_state >> 4));
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickX), left_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::LeftStickY), left_axis_y);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickX), right_axis_x);
    m_callbacks.on_stick_data(static_cast<int>(Joycon_PadAxes::RightStickY), right_axis_y);
}

f32 JoyconPoller::GetAxisValue(u16 raw_value, Joycon_StickAxisCalibration calibration) const
{
    const f32 value = static_cast<f32>(raw_value - calibration.center);
    if (value > 0.0f)
    {
        return value / calibration.max;
    }
    return value / calibration.min;
}

std::pair<f32, f32> JoyconPoller::GetPassiveAxisValue(Joycon_PassivePadStick raw_value) const
{
    switch (raw_value)
    {
    case Joycon_PassivePadStick::Right:
        return {1.0f, 0.0f};
    case Joycon_PassivePadStick::RightDown:
        return {1.0f, -1.0f};
    case Joycon_PassivePadStick::Down:
        return {0.0f, -1.0f};
    case Joycon_PassivePadStick::DownLeft:
        return {-1.0f, -1.0f};
    case Joycon_PassivePadStick::Left:
        return {-1.0f, 0.0f};
    case Joycon_PassivePadStick::LeftUp:
        return {-1.0f, 1.0f};
    case Joycon_PassivePadStick::Up:
        return {0.0f, 1.0f};
    case Joycon_PassivePadStick::UpRight:
        return {1.0f, 1.0f};
    case Joycon_PassivePadStick::Neutral:
    default:
        return {0.0f, 0.0f};
    }
}

f32 JoyconPoller::GetAccelerometerValue(s16 raw, const Joycon_MotionSensorCalibration & cal, Joycon_AccelerometerSensitivity sensitivity) const
{
    const f32 value = raw * (1.0f / (cal.scale - cal.offset)) * 4;
    switch (sensitivity)
    {
    case Joycon_AccelerometerSensitivity::G2:
        return value / 4.0f;
    case Joycon_AccelerometerSensitivity::G4:
        return value / 2.0f;
    case Joycon_AccelerometerSensitivity::G8:
        return value;
    case Joycon_AccelerometerSensitivity::G16:
        return value * 2.0f;
    }
    return value;
}

f32 JoyconPoller::GetGyroValue(s16 raw, const Joycon_MotionSensorCalibration & cal, Joycon_GyroSensitivity sensitivity) const
{
    const f32 value = (raw - cal.offset) * (936.0f / (cal.scale - cal.offset)) / 360.0f;
    switch (sensitivity)
    {
    case Joycon_GyroSensitivity::DPS250:
        return value / 8.0f;
    case Joycon_GyroSensitivity::DPS500:
        return value / 4.0f;
    case Joycon_GyroSensitivity::DPS1000:
        return value / 2.0f;
    case Joycon_GyroSensitivity::DPS2000:
        return value;
    }
    return value;
}

s16 JoyconPoller::GetRawIMUValues(std::size_t sensor, size_t axis, const Joycon_InputReportActive & input) const
{
    return input.motion_input[(sensor * 3) + axis];
}

Joycon_MotionData JoyconPoller::GetMotionInput(const Joycon_InputReportActive & input, const Joycon_MotionStatus & motion_status) const
{
    Joycon_MotionData motion{};
    const std::array<Joycon_MotionSensorCalibration, 3> & accel_cal = m_motionCalibration.accelerometer;
    const std::array<Joycon_MotionSensorCalibration, 3> & gyro_cal = m_motionCalibration.gyro;
    const s16 raw_accel_x = input.motion_input[1];
    const s16 raw_accel_y = input.motion_input[0];
    const s16 raw_accel_z = input.motion_input[2];
    const s16 raw_gyro_x = input.motion_input[4];
    const s16 raw_gyro_y = input.motion_input[3];
    const s16 raw_gyro_z = input.motion_input[5];

    motion.delta_timestamp = motion_status.delta_time;
    motion.accel_x = GetAccelerometerValue(raw_accel_x, accel_cal[1], motion_status.accelerometer_sensitivity);
    motion.accel_y = GetAccelerometerValue(raw_accel_y, accel_cal[0], motion_status.accelerometer_sensitivity);
    motion.accel_z = GetAccelerometerValue(raw_accel_z, accel_cal[2], motion_status.accelerometer_sensitivity);
    motion.gyro_x = GetGyroValue(raw_gyro_x, gyro_cal[1], motion_status.gyro_sensitivity);
    motion.gyro_y = GetGyroValue(raw_gyro_y, gyro_cal[0], motion_status.gyro_sensitivity);
    motion.gyro_z = GetGyroValue(raw_gyro_z, gyro_cal[2], motion_status.gyro_sensitivity);

    // TODO(German77): Return all three samples data
    return motion;
}
