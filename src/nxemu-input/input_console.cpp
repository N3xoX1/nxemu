// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input_console.h"
#include "input_converter.h"
#include "input_settings.h"
#include "yuzu_common/logging/log.h"

namespace
{
void UpdateConsoleMotion(InputConsoleMotion & motion, const MotionInput & emulated, f32 sensitivity)
{
    const vec3f_t accel = emulated.GetAcceleration();
    const vec3f_t gyro = emulated.GetGyroscope();
    const vec3f_t rotation = emulated.GetRotations();
    const std::array<vec3f_t, 3> orientation = emulated.GetOrientation();
    motion.accel = accel;
    motion.gyro = gyro;
    motion.rotation = rotation;
    motion.orientation[0] = orientation[0];
    motion.orientation[1] = orientation[1];
    motion.orientation[2] = orientation[2];
    motion.is_at_rest = !emulated.IsMoving(sensitivity);
}
} // namespace

InputConsole::InputConsole() = default;

InputConsole::~InputConsole() = default;

void InputConsole::ReloadFromSettings()
{
    // Using first motion device from player 1. No need to assign any unique config at the moment
    const InputPlayer & player = inputSettings.players[0];
    m_motionParams[0] = Common::ParamPackage(player.motions[0]);

    ReloadInput();
}

void InputConsole::SetTouchParams()
{
    std::size_t index = 0;

    // We can't use mouse as touch if native mouse is enabled
    if (!inputSettings.mouse_enabled)
    {
        m_touchParams[index++] = Common::ParamPackage{"engine:mouse,axis_x:0,axis_y:1,button:0,port:2"};
    }

    for (int i = 0; i < static_cast<int>(INPUT_MAX_TOUCH_FINGERS); i++)
    {
        Common::ParamPackage touchscreen_param{};
        touchscreen_param.Set("engine", "touch");
        touchscreen_param.Set("axis_x", i * 2);
        touchscreen_param.Set("axis_y", (i * 2) + 1);
        touchscreen_param.Set("button", i);
        m_touchParams[index++] = std::move(touchscreen_param);
    }
}

void InputConsole::ReloadInput()
{
    // If you load any device here add the equivalent to the UnloadInput() function
    SetTouchParams();

    m_motionParams[1] = Common::ParamPackage{"engine:virtual_gamepad,port:8,motion:0"};

    for (std::size_t index = 0; index < m_motionDevices.size(); ++index)
    {
        m_motionDevices[index] = CreateInputDevice(m_motionParams[index]);
        if (!m_motionDevices[index])
        {
            continue;
        }
        m_motionDevices[index]->SetCallback({
            .on_change = [this](const CallbackStatus & callback) { SetMotion(callback); },
        });
    }

    // Restore motion state
    {
        std::scoped_lock lock{m_mutex};
        m_motionEmulated.ResetRotations();
        m_motionEmulated.ResetQuaternion();
        UpdateConsoleMotion(m_state.motion, m_motionEmulated, m_motionSensitivity);
    }

    // Unique index for identifying touch device source
    std::size_t index = 0;
    for (std::unique_ptr<InputDevice> & touch_device : m_touchDevices)
    {
        touch_device = CreateInputDevice(m_touchParams[index]);
        if (!touch_device)
        {
            continue;
        }
        touch_device->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetTouch(callback, index);
            },
        });
        index++;
    }
}

void InputConsole::UnloadInput()
{
    for (std::unique_ptr<InputDevice> & motion : m_motionDevices)
    {
        motion.reset();
    }
    for (std::unique_ptr<InputDevice> & touch : m_touchDevices)
    {
        touch.reset();
    }
}

void InputConsole::SetMotion(const CallbackStatus & callback)
{
    std::scoped_lock lock{m_mutex};
    m_motionRawStatus = TransformToMotion(callback);
    m_motionEmulated.SetAcceleration(vec3f_t{
        m_motionRawStatus.accel.x.value,
        m_motionRawStatus.accel.y.value,
        m_motionRawStatus.accel.z.value,
    });
    m_motionEmulated.SetGyroscope(vec3f_t{
        m_motionRawStatus.gyro.x.value,
        m_motionRawStatus.gyro.y.value,
        m_motionRawStatus.gyro.z.value,
    });
    m_motionEmulated.UpdateRotation(m_motionRawStatus.delta_timestamp);
    m_motionEmulated.UpdateOrientation(m_motionRawStatus.delta_timestamp);

    InputConsoleMotion & motion = m_state.motion;
    UpdateConsoleMotion(motion, m_motionEmulated, m_motionSensitivity);
    const Common::Quaternion<f32> quaternion = m_motionEmulated.GetQuaternion();
    motion.quaternion[0] = quaternion.xyz.x;
    motion.quaternion[1] = quaternion.xyz.y;
    motion.quaternion[2] = quaternion.xyz.z;
    motion.quaternion[3] = quaternion.w;
    motion.gyro_bias = m_motionEmulated.GetGyroBias();
    // Find what is this value
    motion.verticalization_error = 0.0f;
}

void InputConsole::SetTouch(const CallbackStatus & callback, std::size_t index)
{
    if (index >= MAX_TOUCH_DEVICES)
    {
        return;
    }
    std::scoped_lock lock{m_mutex};

    const TouchStatus touch_input = TransformToTouch(callback);
    std::optional<std::size_t> touch_index = GetIndexFromFingerId(index);
    bool is_new_input = false;

    if (!touch_index.has_value() && touch_input.pressed.value)
    {
        touch_index = GetNextFreeIndex();
        is_new_input = true;
    }

    // No free entries or invalid state. Ignore input
    if (!touch_index.has_value())
    {
        return;
    }

    TouchStatus & touch_value = m_touchValues[touch_index.value()];

    if (is_new_input)
    {
        touch_value.pressed.value = true;
        touch_value.id = static_cast<int>(index);
    }

    touch_value.x = touch_input.x;
    touch_value.y = touch_input.y;

    if (!touch_input.pressed.value)
    {
        touch_value.pressed.value = false;
    }

    // Touch outside allowed range. Ignore input
    if (touch_index.value() >= INPUT_MAX_TOUCH_FINGERS)
    {
        return;
    }

    InputTouchFinger & finger = m_state.touch[touch_index.value()];
    finger = {};
    finger.x = touch_value.x.value;
    finger.y = touch_value.y.value;
    finger.id = static_cast<u32>(touch_index.value());
    finger.pressed = touch_input.pressed.value;
}

void InputConsole::GetState(InputConsoleState & out_state) const
{
    std::scoped_lock lock{m_mutex};
    out_state = m_state;
}

std::optional<std::size_t> InputConsole::GetIndexFromFingerId(std::size_t finger_id) const
{
    for (std::size_t index = 0; index < MAX_TOUCH_DEVICES; ++index)
    {
        const TouchStatus & finger = m_touchValues[index];
        if (!finger.pressed.value)
        {
            continue;
        }
        if (finger.id == static_cast<int>(finger_id))
        {
            return index;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> InputConsole::GetNextFreeIndex() const
{
    for (std::size_t index = 0; index < MAX_TOUCH_DEVICES; ++index)
    {
        if (!m_touchValues[index].pressed.value)
        {
            return index;
        }
    }
    return std::nullopt;
}
