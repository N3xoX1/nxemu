// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input_console.h"
#include "input_converter.h"
#include "input_settings.h"
#include "yuzu_common/logging/log.h"

namespace InputModule
{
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
    motion_params[0] = Common::ParamPackage(player.motions[0]);

    ReloadInput();
}

void InputConsole::SetTouchParams()
{
    std::size_t index = 0;

    // We can't use mouse as touch if native mouse is enabled
    if (!inputSettings.mouse_enabled)
    {
        touch_params[index++] = Common::ParamPackage{"engine:mouse,axis_x:0,axis_y:1,button:0,port:2"};
    }

    touch_params[index++] = Common::ParamPackage{"engine:cemuhookudp,axis_x:17,axis_y:18,button:65536"};
    touch_params[index++] = Common::ParamPackage{"engine:cemuhookudp,axis_x:19,axis_y:20,button:131072"};

    for (int i = 0; i < static_cast<int>(INPUT_MAX_TOUCH_FINGERS); i++)
    {
        Common::ParamPackage touchscreen_param{};
        touchscreen_param.Set("engine", "touch");
        touchscreen_param.Set("axis_x", i * 2);
        touchscreen_param.Set("axis_y", (i * 2) + 1);
        touchscreen_param.Set("button", i);
        touch_params[index++] = std::move(touchscreen_param);
    }

    if (inputSettings.touch_from_button_maps.empty())
    {
        LOG_WARNING(Input, "touch_from_button_maps is unset by frontend config");
        return;
    }

    const std::size_t button_index = static_cast<std::size_t>(inputSettings.touch_from_button_map_index);
    if (button_index >= inputSettings.touch_from_button_maps.size())
    {
        return;
    }
    const std::vector<std::string> & touch_buttons = inputSettings.touch_from_button_maps[button_index].buttons;

    // Map the rest of the fingers from touch from button configuration
    for (const std::string & config_entry : touch_buttons)
    {
        if (index >= MaxTouchDevices)
        {
            continue;
        }
        Common::ParamPackage params{config_entry};
        Common::ParamPackage touch_button_params;
        const int x = params.Get("x", 0);
        const int y = params.Get("y", 0);
        params.Erase("x");
        params.Erase("y");
        touch_button_params.Set("engine", "touch_from_button");
        touch_button_params.Set("button", params.Serialize());
        touch_button_params.Set("x", x);
        touch_button_params.Set("y", y);
        touch_params[index] = std::move(touch_button_params);
        index++;
    }
}

void InputConsole::ReloadInput()
{
    // If you load any device here add the equivalent to the UnloadInput() function
    SetTouchParams();

    motion_params[1] = Common::ParamPackage{"engine:virtual_gamepad,port:8,motion:0"};

    for (std::size_t index = 0; index < motion_devices.size(); ++index)
    {
        motion_devices[index] = Common::Input::CreateInputDevice(motion_params[index]);
        if (!motion_devices[index])
        {
            continue;
        }
        motion_devices[index]->SetCallback({
            .on_change = [this](const Common::Input::CallbackStatus & callback) { SetMotion(callback); },
        });
    }

    // Restore motion state
    {
        std::scoped_lock lock{mutex};
        motion_emulated.ResetRotations();
        motion_emulated.ResetQuaternion();
        UpdateConsoleMotion(state.motion, motion_emulated, motion_sensitivity);
    }

    // Unique index for identifying touch device source
    std::size_t index = 0;
    for (std::unique_ptr<Common::Input::InputDevice> & touch_device : touch_devices)
    {
        touch_device = Common::Input::CreateInputDevice(touch_params[index]);
        if (!touch_device)
        {
            continue;
        }
        touch_device->SetCallback({
            .on_change = [this, index](const Common::Input::CallbackStatus & callback) {
                SetTouch(callback, index);
            },
        });
        index++;
    }
}

void InputConsole::UnloadInput()
{
    for (std::unique_ptr<Common::Input::InputDevice> & motion : motion_devices)
    {
        motion.reset();
    }
    for (std::unique_ptr<Common::Input::InputDevice> & touch : touch_devices)
    {
        touch.reset();
    }
}

void InputConsole::SetMotion(const Common::Input::CallbackStatus & callback)
{
    std::scoped_lock lock{mutex};
    motion_raw_status = TransformToMotion(callback);
    motion_emulated.SetAcceleration(vec3f_t{
        motion_raw_status.accel.x.value,
        motion_raw_status.accel.y.value,
        motion_raw_status.accel.z.value,
    });
    motion_emulated.SetGyroscope(vec3f_t{
        motion_raw_status.gyro.x.value,
        motion_raw_status.gyro.y.value,
        motion_raw_status.gyro.z.value,
    });
    motion_emulated.UpdateRotation(motion_raw_status.delta_timestamp);
    motion_emulated.UpdateOrientation(motion_raw_status.delta_timestamp);

    InputConsoleMotion & motion = state.motion;
    UpdateConsoleMotion(motion, motion_emulated, motion_sensitivity);
    const Common::Quaternion<f32> quaternion = motion_emulated.GetQuaternion();
    motion.quaternion[0] = quaternion.xyz.x;
    motion.quaternion[1] = quaternion.xyz.y;
    motion.quaternion[2] = quaternion.xyz.z;
    motion.quaternion[3] = quaternion.w;
    motion.gyro_bias = motion_emulated.GetGyroBias();
    // Find what is this value
    motion.verticalization_error = 0.0f;
}

void InputConsole::SetTouch(const Common::Input::CallbackStatus & callback, std::size_t index)
{
    if (index >= MaxTouchDevices)
    {
        return;
    }
    std::scoped_lock lock{mutex};

    const Common::Input::TouchStatus touch_input = TransformToTouch(callback);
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

    Common::Input::TouchStatus & touch_value = touch_values[touch_index.value()];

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

    InputTouchFinger & finger = state.touch[touch_index.value()];
    finger = {};
    finger.x = touch_value.x.value;
    finger.y = touch_value.y.value;
    finger.id = static_cast<u32>(touch_index.value());
    finger.pressed = touch_input.pressed.value;
}

void InputConsole::GetState(InputConsoleState & out_state) const
{
    std::scoped_lock lock{mutex};
    out_state = state;
}

std::optional<std::size_t> InputConsole::GetIndexFromFingerId(std::size_t finger_id) const
{
    for (std::size_t index = 0; index < MaxTouchDevices; ++index)
    {
        const Common::Input::TouchStatus & finger = touch_values[index];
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
    for (std::size_t index = 0; index < MaxTouchDevices; ++index)
    {
        if (!touch_values[index].pressed.value)
        {
            return index;
        }
    }
    return std::nullopt;
}
} // namespace InputModule
