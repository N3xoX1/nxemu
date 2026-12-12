// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include "input_converter.h"
#include "input_devices.h"

InputDevices::InputDevices() = default;

InputDevices::~InputDevices() = default;

void InputDevices::ReloadFromSettings()
{
    ReloadInput();
}

void InputDevices::ReloadInput()
{
    // If you load any device here add the equivalent to the UnloadInput() function

    // Native Mouse is mapped on port 1, pad 0
    const Common::ParamPackage mouse_params{"engine:mouse,port:1,pad:0"};

    // Keyboard keys is mapped on port 1, pad 0 for normal keys, pad 1 for moddifier keys
    const Common::ParamPackage keyboard_params{"engine:keyboard,port:1"};

    std::size_t key_index = 0;
    for (std::unique_ptr<InputDevice> & mouse_device : mouse_button_devices)
    {
        Common::ParamPackage mouse_button_params = mouse_params;
        mouse_button_params.Set("button", static_cast<int>(key_index));
        mouse_device = CreateInputDevice(mouse_button_params);
        key_index++;
    }

    Common::ParamPackage mouse_position_params = mouse_params;
    mouse_position_params.Set("axis_x", 0);
    mouse_position_params.Set("axis_y", 1);
    mouse_position_params.Set("deadzone", 0.0f);
    mouse_position_params.Set("range", 1.0f);
    mouse_position_params.Set("threshold", 0.0f);
    mouse_stick_device = CreateInputDevice(mouse_position_params);

    // First two axis are reserved for mouse position
    key_index = 2;
    for (std::unique_ptr<InputDevice> & mouse_device : mouse_wheel_devices)
    {
        Common::ParamPackage mouse_wheel_params = mouse_params;
        mouse_wheel_params.Set("axis", static_cast<int>(key_index));
        mouse_device = CreateInputDevice(mouse_wheel_params);
        key_index++;
    }

    key_index = 0;
    for (std::unique_ptr<InputDevice> & keyboard_device : keyboard_devices)
    {
        Common::ParamPackage keyboard_key_params = keyboard_params;
        keyboard_key_params.Set("button", static_cast<int>(key_index));
        keyboard_key_params.Set("pad", 0);
        keyboard_device = CreateInputDevice(keyboard_key_params);
        key_index++;
    }

    key_index = 0;
    for (std::unique_ptr<InputDevice> & keyboard_device : keyboard_modifier_devices)
    {
        Common::ParamPackage keyboard_moddifier_params = keyboard_params;
        keyboard_moddifier_params.Set("button", static_cast<int>(key_index));
        keyboard_moddifier_params.Set("pad", 1);
        keyboard_device = CreateInputDevice(keyboard_moddifier_params);
        key_index++;
    }

    for (std::size_t index = 0; index < mouse_button_devices.size(); ++index)
    {
        if (!mouse_button_devices[index])
        {
            continue;
        }
        mouse_button_devices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetMouseButton(callback, index);
            },
        });
    }

    for (std::size_t index = 0; index < mouse_wheel_devices.size(); ++index)
    {
        if (!mouse_wheel_devices[index])
        {
            continue;
        }
        mouse_wheel_devices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetMouseWheel(callback, index);
            },
        });
    }

    if (mouse_stick_device)
    {
        mouse_stick_device->SetCallback({
            .on_change = [this](const CallbackStatus & callback) {
                SetMousePosition(callback);
            },
        });
    }

    for (std::size_t index = 0; index < keyboard_devices.size(); ++index)
    {
        if (!keyboard_devices[index])
        {
            continue;
        }
        keyboard_devices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetKeyboardButton(callback, index);
            },
        });
    }

    for (std::size_t index = 0; index < keyboard_modifier_devices.size(); ++index)
    {
        if (!keyboard_modifier_devices[index])
        {
            continue;
        }
        keyboard_modifier_devices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetKeyboardModifier(callback, index);
            },
        });
    }
}

void InputDevices::UnloadInput()
{
    for (std::unique_ptr<InputDevice> & button : mouse_button_devices)
    {
        button.reset();
    }
    for (std::unique_ptr<InputDevice> & analog : mouse_wheel_devices)
    {
        analog.reset();
    }
    mouse_stick_device.reset();
    for (std::unique_ptr<InputDevice> & button : keyboard_devices)
    {
        button.reset();
    }
    for (std::unique_ptr<InputDevice> & button : keyboard_modifier_devices)
    {
        button.reset();
    }
}

void InputDevices::SetKeyboardButton(const CallbackStatus & callback, std::size_t index)
{
    if (index >= device_status.keyboard_values.size())
    {
        return;
    }
    std::unique_lock lock{mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = device_status.keyboard_values[index];
    current_status.toggle = new_status.toggle;

    // Update button status with current status
    if (!current_status.toggle)
    {
        current_status.locked = false;
        if (current_status.value != new_status.value)
        {
            current_status.value = new_status.value;
            value_changed = true;
        }
    }
    else
    {
        // Toggle button and lock status
        if (new_status.value && !current_status.locked)
        {
            current_status.locked = true;
            current_status.value = !current_status.value;
            value_changed = true;
        }

        // Unlock button, ready for next press
        if (!new_status.value && current_status.locked)
        {
            current_status.locked = false;
        }
    }

    if (!value_changed)
    {
        return;
    }

    // Index should be converted from NativeKeyboard to KeyboardKeyIndex
    UpdateKey(index, current_status.value);
}

void InputDevices::UpdateKey(std::size_t key_index, bool status)
{
    constexpr std::size_t KEYS_PER_BYTE = 8;
    u8 & entry = device_status.keyboard_state.key[key_index / KEYS_PER_BYTE];
    const u8 mask = static_cast<u8>(1 << (key_index % KEYS_PER_BYTE));
    if (status)
    {
        entry = entry | mask;
    }
    else
    {
        entry = static_cast<u8>(entry & ~mask);
    }
}

static bool EitherPressed(const KeyboardModifierValues & values, KeyboardModifier left, KeyboardModifier right)
{
    return values[(std::size_t)left].value || values[(std::size_t)right].value;
}

void InputDevices::SetKeyboardModifier(const CallbackStatus & callback, std::size_t index)
{
    if (index >= device_status.keyboard_moddifier_values.size())
    {
        return;
    }
    std::unique_lock lock{mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = device_status.keyboard_moddifier_values[index];
    current_status.toggle = new_status.toggle;

    // Update button status with current
    if (!current_status.toggle)
    {
        current_status.locked = false;
        if (current_status.value != new_status.value)
        {
            current_status.value = new_status.value;
            value_changed = true;
        }
    }
    else
    {
        // Toggle button and lock status
        if (new_status.value && !current_status.locked)
        {
            current_status.locked = true;
            current_status.value = !current_status.value;
            value_changed = true;
        }

        // Unlock button ready for next press
        if (!new_status.value && current_status.locked)
        {
            current_status.locked = false;
        }
    }

    if (!value_changed)
    {
        return;
    }

    switch ((KeyboardModifier)index)
    {
    case KeyboardModifier::LeftControl:
    case KeyboardModifier::RightControl:
        device_status.keyboard_moddifier_state.control.Assign(EitherPressed(device_status.keyboard_moddifier_values, KeyboardModifier::LeftControl, KeyboardModifier::RightControl));
        break;
    case KeyboardModifier::LeftShift:
    case KeyboardModifier::RightShift:
        device_status.keyboard_moddifier_state.shift.Assign(EitherPressed(device_status.keyboard_moddifier_values, KeyboardModifier::LeftShift, KeyboardModifier::RightShift));
        break;
    case KeyboardModifier::LeftAlt:
        device_status.keyboard_moddifier_state.left_alt.Assign(current_status.value);
        break;
    case KeyboardModifier::RightAlt:
        device_status.keyboard_moddifier_state.right_alt.Assign(current_status.value);
        break;
    case KeyboardModifier::LeftMeta:
    case KeyboardModifier::RightMeta:
        device_status.keyboard_moddifier_state.gui.Assign(EitherPressed(device_status.keyboard_moddifier_values, KeyboardModifier::LeftMeta, KeyboardModifier::RightMeta));
        break;
    case KeyboardModifier::CapsLock:
        device_status.keyboard_moddifier_state.caps_lock.Assign(current_status.value);
        break;
    case KeyboardModifier::ScrollLock:
        device_status.keyboard_moddifier_state.scroll_lock.Assign(current_status.value);
        break;
    case KeyboardModifier::NumLock:
        device_status.keyboard_moddifier_state.num_lock.Assign(current_status.value);
        break;
    case KeyboardModifier::Katakana:
        device_status.keyboard_moddifier_state.katakana.Assign(current_status.value);
        break;
    case KeyboardModifier::Hiragana:
        device_status.keyboard_moddifier_state.hiragana.Assign(current_status.value);
        break;
    case KeyboardModifier::NumKeyboardMods:
        break;
    }
}

void InputDevices::SetMouseButton(const CallbackStatus & callback, std::size_t index)
{
    if (index >= device_status.mouse_button_values.size())
    {
        return;
    }
    std::unique_lock lock{mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = device_status.mouse_button_values[index];
    current_status.toggle = new_status.toggle;

    // Update button status with current
    if (!current_status.toggle)
    {
        current_status.locked = false;
        if (current_status.value != new_status.value)
        {
            current_status.value = new_status.value;
            value_changed = true;
        }
    }
    else
    {
        // Toggle button and lock status
        if (new_status.value && !current_status.locked)
        {
            current_status.locked = true;
            current_status.value = !current_status.value;
            value_changed = true;
        }

        // Unlock button ready for next press
        if (!new_status.value && current_status.locked)
        {
            current_status.locked = false;
        }
    }

    if (!value_changed)
    {
        return;
    }

    switch ((MouseButton)index)
    {
    case MouseButton::Left:
        device_status.mouse_button_state.left.Assign(current_status.value);
        break;
    case MouseButton::Right:
        device_status.mouse_button_state.right.Assign(current_status.value);
        break;
    case MouseButton::Middle:
        device_status.mouse_button_state.middle.Assign(current_status.value);
        break;
    case MouseButton::Forward:
        device_status.mouse_button_state.forward.Assign(current_status.value);
        break;
    case MouseButton::Back:
        device_status.mouse_button_state.back.Assign(current_status.value);
        break;
    case MouseButton::NumMouseButtons:
        break;
    }
}

void InputDevices::SetMouseWheel(const CallbackStatus & callback, std::size_t index)
{
    if (index >= device_status.mouse_wheel_values.size())
    {
        return;
    }
    std::unique_lock lock{mutex};
    const AnalogStatus analog_value = TransformToAnalog(callback);

    device_status.mouse_wheel_values[index] = analog_value;

    switch ((MouseWheel)index)
    {
    case MouseWheel::X:
        device_status.mouse_wheel_state.x = static_cast<s32>(analog_value.value);
        break;
    case MouseWheel::Y:
        device_status.mouse_wheel_state.y = static_cast<s32>(analog_value.value);
        break;
    case MouseWheel::NumMouseWheels:
        break;
    }
}

void InputDevices::SetMousePosition(const CallbackStatus & callback)
{
    std::unique_lock lock{mutex};
    const TouchStatus touch_value = TransformToTouch(callback);

    device_status.mouse_stick_value = touch_value;

    device_status.mouse_position_state.x = touch_value.x.value;
    device_status.mouse_position_state.y = touch_value.y.value;
}

void InputDevices::GetKeyboardState(InputKeyboardState & state) const
{
    std::scoped_lock lock{mutex};
    static_assert(sizeof(state.keys) == sizeof(device_status.keyboard_state.key));
    std::memcpy(state.keys, device_status.keyboard_state.key.data(), sizeof(state.keys));
    state.modifiers = device_status.keyboard_moddifier_state.raw;
}

void InputDevices::GetMouseState(InputMouseState & state) const
{
    std::scoped_lock lock{mutex};
    state.buttons = device_status.mouse_button_state.raw;
    state.x = device_status.mouse_position_state.x;
    state.y = device_status.mouse_position_state.y;
    state.wheel_x = device_status.mouse_wheel_state.x;
    state.wheel_y = device_status.mouse_wheel_state.y;
}
