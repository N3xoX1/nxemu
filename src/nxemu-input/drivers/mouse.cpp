// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <math.h>
#include <thread>

#include "drivers/mouse.h"
#include "input_settings.h"
#include "yuzu_common/param_package.h"
#include "yuzu_common/thread.h"

constexpr int update_time = 10;
constexpr float default_panning_sensitivity = 0.0010f;
constexpr float default_stick_sensitivity = 0.0006f;
constexpr float default_deadzone_counterweight = 0.01f;
constexpr float default_motion_panning_sensitivity = 2.5f;
constexpr float default_motion_sensitivity = 0.416f;
constexpr float maximum_rotation_speed = 2.0f;
constexpr float maximum_stick_range = 1.5f;
constexpr int mouse_axis_x = 0;
constexpr int mouse_axis_y = 1;
constexpr int wheel_axis_x = 2;
constexpr int wheel_axis_y = 3;
constexpr PadIdentifier identifier = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};

constexpr PadIdentifier motion_identifier = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 1,
};

constexpr PadIdentifier real_mouse_identifier = {
    .guid = Common::UUID{},
    .port = 1,
    .pad = 0,
};

constexpr PadIdentifier touch_identifier = {
    .guid = Common::UUID{},
    .port = 2,
    .pad = 0,
};

MouseDriver::MouseDriver(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
    PreSetController(identifier);
    PreSetController(real_mouse_identifier);
    PreSetController(touch_identifier);
    PreSetController(motion_identifier);

    // Initialize all mouse axis
    PreSetAxis(identifier, mouse_axis_x);
    PreSetAxis(identifier, mouse_axis_y);
    PreSetAxis(identifier, wheel_axis_x);
    PreSetAxis(identifier, wheel_axis_y);
    PreSetAxis(real_mouse_identifier, mouse_axis_x);
    PreSetAxis(real_mouse_identifier, mouse_axis_y);
    PreSetAxis(touch_identifier, mouse_axis_x);
    PreSetAxis(touch_identifier, mouse_axis_y);

    // Initialize variables
    m_mouseOrigin = {};
    m_lastMousePosition = {};
    m_wheelPosition = {};
    m_lastMouseChange = {};
    m_lastMotionChange = {};

    m_updateThread = std::jthread([this](std::stop_token stop_token) { UpdateThread(stop_token); });
}

void MouseDriver::UpdateThread(std::stop_token stop_token)
{
    Common::SetCurrentThreadName("Mouse");

    while (!stop_token.stop_requested())
    {
        UpdateStickInput();
        UpdateMotionInput();

        std::this_thread::sleep_for(std::chrono::milliseconds(update_time));
    }
}

void MouseDriver::UpdateStickInput()
{
    if (!IsMousePanningEnabled())
    {
        return;
    }

    const float length = m_lastMouseChange.Length();

    // Prevent input from exceeding the max range (1.0f) too much,
    // but allow some room to make it easier to sustain
    if (length > maximum_stick_range)
    {
        m_lastMouseChange /= length;
        m_lastMouseChange *= maximum_stick_range;
    }

    SetAxis(identifier, mouse_axis_x, m_lastMouseChange.x);
    SetAxis(identifier, mouse_axis_y, -m_lastMouseChange.y);

    // Decay input over time
    const float clamped_length = std::min(1.0f, length);
    const float decay_strength = inputSettings.mouse_panning_decay_strength;
    const float decay = 1 - clamped_length * clamped_length * decay_strength * 0.01f;
    const float min_decay = inputSettings.mouse_panning_min_decay;
    const float clamped_decay = std::min(1 - min_decay / 100.0f, decay);
    m_lastMouseChange *= clamped_decay;
}

void MouseDriver::UpdateMotionInput()
{
    const float sensitivity = IsMousePanningEnabled() ? default_motion_panning_sensitivity : default_motion_sensitivity;

    const float rotation_velocity = std::sqrt(m_lastMotionChange.x * m_lastMotionChange.x + m_lastMotionChange.y * m_lastMotionChange.y);

    // Clamp rotation speed
    if (rotation_velocity > maximum_rotation_speed / sensitivity)
    {
        const float multiplier = maximum_rotation_speed / rotation_velocity / sensitivity;
        m_lastMotionChange.x = m_lastMotionChange.x * multiplier;
        m_lastMotionChange.y = m_lastMotionChange.y * multiplier;
    }

    const BasicMotion motion_data{
        .gyro_x = m_lastMotionChange.x * sensitivity,
        .gyro_y = m_lastMotionChange.y * sensitivity,
        .gyro_z = m_lastMotionChange.z * sensitivity,
        .accel_x = 0,
        .accel_y = 0,
        .accel_z = 0,
        .delta_timestamp = update_time * 1000,
    };

    if (IsMousePanningEnabled())
    {
        m_lastMotionChange.x = 0;
        m_lastMotionChange.y = 0;
    }
    m_lastMotionChange.z = 0;

    SetMotion(motion_identifier, 0, motion_data);
}

void MouseDriver::Move(int x, int y, int center_x, int center_y)
{
    if (IsMousePanningEnabled())
    {
        const Common::Vec2<float> mouse_change = (Common::MakeVec(x, y) - Common::MakeVec(center_x, center_y)).Cast<float>();
        const float x_sensitivity = inputSettings.mouse_panning_x_sensitivity * default_panning_sensitivity;
        const float y_sensitivity = inputSettings.mouse_panning_y_sensitivity * default_panning_sensitivity;
        const float deadzone_counterweight = inputSettings.mouse_panning_deadzone_counterweight * default_deadzone_counterweight;

        m_lastMotionChange += {-mouse_change.y * x_sensitivity, -mouse_change.x * y_sensitivity, 0};
        m_lastMouseChange.x += mouse_change.x * x_sensitivity;
        m_lastMouseChange.y += mouse_change.y * y_sensitivity;

        // Bind the mouse change to [0 <= deadzone_counterweight <= 1.0]
        const float length = m_lastMouseChange.Length();
        if (length < deadzone_counterweight && length != 0.0f)
        {
            m_lastMouseChange /= length;
            m_lastMouseChange *= deadzone_counterweight;
        }

        return;
    }

    if (m_buttonPressed)
    {
        const Common::Vec2<int> mouse_move = Common::MakeVec<int>(x, y) - m_mouseOrigin;
        const float x_sensitivity = inputSettings.mouse_panning_x_sensitivity * default_stick_sensitivity;
        const float y_sensitivity = inputSettings.mouse_panning_y_sensitivity * default_stick_sensitivity;
        SetAxis(identifier, mouse_axis_x, static_cast<float>(mouse_move.x) * x_sensitivity);
        SetAxis(identifier, mouse_axis_y, static_cast<float>(-mouse_move.y) * y_sensitivity);

        m_lastMotionChange = {
            static_cast<float>(-mouse_move.y) * x_sensitivity,
            static_cast<float>(-mouse_move.x) * y_sensitivity,
            m_lastMotionChange.z,
        };
    }
}

void MouseDriver::MouseMove(f32 touch_x, f32 touch_y)
{
    SetAxis(real_mouse_identifier, mouse_axis_x, touch_x);
    SetAxis(real_mouse_identifier, mouse_axis_y, touch_y);
}

void MouseDriver::TouchMove(f32 touch_x, f32 touch_y)
{
    SetAxis(touch_identifier, mouse_axis_x, touch_x);
    SetAxis(touch_identifier, mouse_axis_y, touch_y);
}

void MouseDriver::PressButton(int x, int y, HostMouseButton button)
{
    SetButton(identifier, static_cast<int>(button), true);

    // Set initial analog parameters
    m_mouseOrigin = {x, y};
    m_lastMousePosition = {x, y};
    m_buttonPressed = true;
}

void MouseDriver::PressMouseButton(HostMouseButton button)
{
    SetButton(real_mouse_identifier, static_cast<int>(button), true);
}

void MouseDriver::PressTouchButton(f32 touch_x, f32 touch_y, HostMouseButton button)
{
    SetAxis(touch_identifier, mouse_axis_x, touch_x);
    SetAxis(touch_identifier, mouse_axis_y, touch_y);
    SetButton(touch_identifier, static_cast<int>(button), true);
}

void MouseDriver::ReleaseButton(HostMouseButton button)
{
    SetButton(identifier, static_cast<int>(button), false);
    SetButton(real_mouse_identifier, static_cast<int>(button), false);
    SetButton(touch_identifier, static_cast<int>(button), false);

    if (!IsMousePanningEnabled())
    {
        SetAxis(identifier, mouse_axis_x, 0);
        SetAxis(identifier, mouse_axis_y, 0);
    }

    m_lastMotionChange.x = 0;
    m_lastMotionChange.y = 0;

    m_buttonPressed = false;
}

void MouseDriver::MouseWheelChange(int x, int y)
{
    m_wheelPosition.x += x;
    m_wheelPosition.y += y;
    m_lastMotionChange.z += static_cast<f32>(y);
    SetAxis(identifier, wheel_axis_x, static_cast<f32>(m_wheelPosition.x));
    SetAxis(identifier, wheel_axis_y, static_cast<f32>(m_wheelPosition.y));
}

void MouseDriver::ReleaseAllButtons()
{
    ResetButtonState();
    m_buttonPressed = false;
}

bool MouseDriver::IsMousePanningEnabled()
{
    // Disable mouse panning when a real mouse is connected
    return inputSettings.mouse_panning && !inputSettings.mouse_enabled;
}

std::vector<Common::ParamPackage> MouseDriver::GetInputDevices() const
{
    std::vector<Common::ParamPackage> devices;
    devices.emplace_back(Common::ParamPackage{
        {"engine", GetEngineName()},
        {"display", "Keyboard/Mouse"},
    });
    return devices;
}

AnalogMapping MouseDriver::GetAnalogMappingForDevice([[maybe_unused]] const IParamPackage & params)
{
    // Only overwrite different buttons from default
    AnalogMapping mapping = {};
    Common::ParamPackage right_analog_params;
    right_analog_params.Set("engine", GetEngineName());
    right_analog_params.Set("axis_x", 0);
    right_analog_params.Set("axis_y", 1);
    right_analog_params.Set("threshold", 0.5f);
    right_analog_params.Set("range", 1.0f);
    right_analog_params.Set("deadzone", 0.0f);
    mapping.insert_or_assign(NativeAnalogValues::RStick, std::move(right_analog_params));
    return mapping;
}

ButtonNames MouseDriver::GetUIButtonName(const IParamPackage & params) const
{
    const HostMouseButton button = static_cast<HostMouseButton>(params.GetInt("button", 0));
    switch (button)
    {
    case HostMouseButton::Left:
        return ButtonNames::ButtonLeft;
    case HostMouseButton::Right:
        return ButtonNames::ButtonRight;
    case HostMouseButton::Wheel:
        return ButtonNames::ButtonMouseWheel;
    case HostMouseButton::Backward:
        return ButtonNames::ButtonBackward;
    case HostMouseButton::Forward:
        return ButtonNames::ButtonForward;
    case HostMouseButton::Task:
        return ButtonNames::ButtonTask;
    case HostMouseButton::Extra:
        return ButtonNames::ButtonExtra;
    case HostMouseButton::Undefined:
    default:
        return ButtonNames::Undefined;
    }
}

ButtonNames MouseDriver::GetUIName(const IParamPackage & params) const
{
    if (params.Has("button"))
    {
        return GetUIButtonName(params);
    }
    if (params.Has("axis"))
    {
        return ButtonNames::Value;
    }
    if (params.Has("axis_x") && params.Has("axis_y") && params.Has("axis_z"))
    {
        return ButtonNames::Engine;
    }
    if (params.Has("motion"))
    {
        return ButtonNames::Engine;
    }

    return ButtonNames::Invalid;
}
