// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <math.h>
#include <thread>

#include "drivers/mouse.h"
#include "input_settings.h"
#include "yuzu_common/param_package.h"
#include "yuzu_common/thread.h"

constexpr int MOUSE_UPDATE_INTERVAL_MS = 10;
constexpr float MOUSE_DEFAULT_PANNING_SENSITIVITY = 0.0010f;
constexpr float MOUSE_DEFAULT_STICK_SENSITIVITY = 0.0006f;
constexpr float MOUSE_DEFAULT_DEADZONE_COUNTERWEIGHT = 0.01f;
constexpr float MOUSE_DEFAULT_MOTION_PANNING_SENSITIVITY = 2.5f;
constexpr float MOUSE_DEFAULT_MOTION_SENSITIVITY = 0.416f;
constexpr float MOUSE_MAXIMUM_ROTATION_SPEED = 2.0f;
constexpr float MOUSE_MAXIMUM_STICK_RANGE = 1.5f;
constexpr int MOUSE_AXIS_X = 0;
constexpr int MOUSE_AXIS_Y = 1;
constexpr int MOUSE_WHEEL_AXIS_X = 2;
constexpr int MOUSE_WHEEL_AXIS_Y = 3;
constexpr PadIdentifier MOUSE_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};

constexpr PadIdentifier MOUSE_MOTION_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 1,
};

constexpr PadIdentifier REAL_MOUSE_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 1,
    .pad = 0,
};

constexpr PadIdentifier MOUSE_TOUCH_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 2,
    .pad = 0,
};

MouseDriver::MouseDriver(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
    PreSetController(MOUSE_IDENTIFIER);
    PreSetController(REAL_MOUSE_IDENTIFIER);
    PreSetController(MOUSE_TOUCH_IDENTIFIER);
    PreSetController(MOUSE_MOTION_IDENTIFIER);

    // Initialize all mouse axis
    PreSetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_X);
    PreSetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_Y);
    PreSetAxis(MOUSE_IDENTIFIER, MOUSE_WHEEL_AXIS_X);
    PreSetAxis(MOUSE_IDENTIFIER, MOUSE_WHEEL_AXIS_Y);
    PreSetAxis(REAL_MOUSE_IDENTIFIER, MOUSE_AXIS_X);
    PreSetAxis(REAL_MOUSE_IDENTIFIER, MOUSE_AXIS_Y);
    PreSetAxis(MOUSE_TOUCH_IDENTIFIER, MOUSE_AXIS_X);
    PreSetAxis(MOUSE_TOUCH_IDENTIFIER, MOUSE_AXIS_Y);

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

        std::this_thread::sleep_for(std::chrono::milliseconds(MOUSE_UPDATE_INTERVAL_MS));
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
    if (length > MOUSE_MAXIMUM_STICK_RANGE)
    {
        m_lastMouseChange /= length;
        m_lastMouseChange *= MOUSE_MAXIMUM_STICK_RANGE;
    }

    SetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_X, m_lastMouseChange.x);
    SetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_Y, -m_lastMouseChange.y);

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
    const float sensitivity = IsMousePanningEnabled() ? MOUSE_DEFAULT_MOTION_PANNING_SENSITIVITY : MOUSE_DEFAULT_MOTION_SENSITIVITY;

    const float rotation_velocity = std::sqrt(m_lastMotionChange.x * m_lastMotionChange.x + m_lastMotionChange.y * m_lastMotionChange.y);

    // Clamp rotation speed
    if (rotation_velocity > MOUSE_MAXIMUM_ROTATION_SPEED / sensitivity)
    {
        const float multiplier = MOUSE_MAXIMUM_ROTATION_SPEED / rotation_velocity / sensitivity;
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
        .delta_timestamp = MOUSE_UPDATE_INTERVAL_MS * 1000,
    };

    if (IsMousePanningEnabled())
    {
        m_lastMotionChange.x = 0;
        m_lastMotionChange.y = 0;
    }
    m_lastMotionChange.z = 0;

    SetMotion(MOUSE_MOTION_IDENTIFIER, 0, motion_data);
}

void MouseDriver::Move(int x, int y, int center_x, int center_y)
{
    if (IsMousePanningEnabled())
    {
        const Common::Vec2<float> mouse_change = (Common::MakeVec(x, y) - Common::MakeVec(center_x, center_y)).Cast<float>();
        const float x_sensitivity = inputSettings.mouse_panning_x_sensitivity * MOUSE_DEFAULT_PANNING_SENSITIVITY;
        const float y_sensitivity = inputSettings.mouse_panning_y_sensitivity * MOUSE_DEFAULT_PANNING_SENSITIVITY;
        const float deadzone_counterweight = inputSettings.mouse_panning_deadzone_counterweight * MOUSE_DEFAULT_DEADZONE_COUNTERWEIGHT;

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
        const float x_sensitivity = inputSettings.mouse_panning_x_sensitivity * MOUSE_DEFAULT_STICK_SENSITIVITY;
        const float y_sensitivity = inputSettings.mouse_panning_y_sensitivity * MOUSE_DEFAULT_STICK_SENSITIVITY;
        SetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_X, static_cast<float>(mouse_move.x) * x_sensitivity);
        SetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_Y, static_cast<float>(-mouse_move.y) * y_sensitivity);

        m_lastMotionChange = {
            static_cast<float>(-mouse_move.y) * x_sensitivity,
            static_cast<float>(-mouse_move.x) * y_sensitivity,
            m_lastMotionChange.z,
        };
    }
}

void MouseDriver::MouseMove(f32 touch_x, f32 touch_y)
{
    SetAxis(REAL_MOUSE_IDENTIFIER, MOUSE_AXIS_X, touch_x);
    SetAxis(REAL_MOUSE_IDENTIFIER, MOUSE_AXIS_Y, touch_y);
}

void MouseDriver::TouchMove(f32 touch_x, f32 touch_y)
{
    SetAxis(MOUSE_TOUCH_IDENTIFIER, MOUSE_AXIS_X, touch_x);
    SetAxis(MOUSE_TOUCH_IDENTIFIER, MOUSE_AXIS_Y, touch_y);
}

void MouseDriver::PressButton(int x, int y, HostMouseButton button)
{
    SetButton(MOUSE_IDENTIFIER, static_cast<int>(button), true);

    // Set initial analog parameters
    m_mouseOrigin = {x, y};
    m_lastMousePosition = {x, y};
    m_buttonPressed = true;
}

void MouseDriver::PressMouseButton(HostMouseButton button)
{
    SetButton(REAL_MOUSE_IDENTIFIER, static_cast<int>(button), true);
}

void MouseDriver::PressTouchButton(f32 touch_x, f32 touch_y, HostMouseButton button)
{
    SetAxis(MOUSE_TOUCH_IDENTIFIER, MOUSE_AXIS_X, touch_x);
    SetAxis(MOUSE_TOUCH_IDENTIFIER, MOUSE_AXIS_Y, touch_y);
    SetButton(MOUSE_TOUCH_IDENTIFIER, static_cast<int>(button), true);
}

void MouseDriver::ReleaseButton(HostMouseButton button)
{
    SetButton(MOUSE_IDENTIFIER, static_cast<int>(button), false);
    SetButton(REAL_MOUSE_IDENTIFIER, static_cast<int>(button), false);
    SetButton(MOUSE_TOUCH_IDENTIFIER, static_cast<int>(button), false);

    if (!IsMousePanningEnabled())
    {
        SetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_X, 0);
        SetAxis(MOUSE_IDENTIFIER, MOUSE_AXIS_Y, 0);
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
    SetAxis(MOUSE_IDENTIFIER, MOUSE_WHEEL_AXIS_X, static_cast<f32>(m_wheelPosition.x));
    SetAxis(MOUSE_IDENTIFIER, MOUSE_WHEEL_AXIS_Y, static_cast<f32>(m_wheelPosition.y));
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
