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

    // Keyboard keys is mapped on port 1, pad 0 for normal keys, pad 1 for modifier keys
    const Common::ParamPackage keyboard_params{"engine:keyboard,port:1"};

    std::size_t key_index = 0;
    for (std::unique_ptr<InputDevice> & mouse_device : m_mouseButtonDevices)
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
    m_mouseStickDevice = CreateInputDevice(mouse_position_params);

    // First two axis are reserved for mouse position
    key_index = 2;
    for (std::unique_ptr<InputDevice> & mouse_device : m_mouseWheelDevices)
    {
        Common::ParamPackage mouse_wheel_params = mouse_params;
        mouse_wheel_params.Set("axis", static_cast<int>(key_index));
        mouse_device = CreateInputDevice(mouse_wheel_params);
        key_index++;
    }

    key_index = 0;
    for (std::unique_ptr<InputDevice> & keyboard_device : m_keyboardDevices)
    {
        Common::ParamPackage keyboard_key_params = keyboard_params;
        keyboard_key_params.Set("button", static_cast<int>(key_index));
        keyboard_key_params.Set("pad", 0);
        keyboard_device = CreateInputDevice(keyboard_key_params);
        key_index++;
    }

    key_index = 0;
    for (std::unique_ptr<InputDevice> & keyboard_device : m_keyboardModifierDevices)
    {
        Common::ParamPackage keyboard_modifier_params = keyboard_params;
        keyboard_modifier_params.Set("button", static_cast<int>(key_index));
        keyboard_modifier_params.Set("pad", 1);
        keyboard_device = CreateInputDevice(keyboard_modifier_params);
        key_index++;
    }

    for (std::size_t index = 0; index < m_mouseButtonDevices.size(); ++index)
    {
        if (!m_mouseButtonDevices[index])
        {
            continue;
        }
        m_mouseButtonDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetMouseButton(callback, index);
            },
        });
    }

    for (std::size_t index = 0; index < m_mouseWheelDevices.size(); ++index)
    {
        if (!m_mouseWheelDevices[index])
        {
            continue;
        }
        m_mouseWheelDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetMouseWheel(callback, index);
            },
        });
    }

    if (m_mouseStickDevice)
    {
        m_mouseStickDevice->SetCallback({
            .on_change = [this](const CallbackStatus & callback) {
                SetMousePosition(callback);
            },
        });
    }

    for (std::size_t index = 0; index < m_keyboardDevices.size(); ++index)
    {
        if (!m_keyboardDevices[index])
        {
            continue;
        }
        m_keyboardDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetKeyboardButton(callback, index);
            },
        });
    }

    for (std::size_t index = 0; index < m_keyboardModifierDevices.size(); ++index)
    {
        if (!m_keyboardModifierDevices[index])
        {
            continue;
        }
        m_keyboardModifierDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetKeyboardModifier(callback, index);
            },
        });
    }
}

void InputDevices::UnloadInput()
{
    for (std::unique_ptr<InputDevice> & button : m_mouseButtonDevices)
    {
        button.reset();
    }
    for (std::unique_ptr<InputDevice> & analog : m_mouseWheelDevices)
    {
        analog.reset();
    }
    m_mouseStickDevice.reset();
    for (std::unique_ptr<InputDevice> & button : m_keyboardDevices)
    {
        button.reset();
    }
    for (std::unique_ptr<InputDevice> & button : m_keyboardModifierDevices)
    {
        button.reset();
    }
}

void InputDevices::SetKeyboardButton(const CallbackStatus & callback, std::size_t index)
{
    if (index >= m_deviceStatus.keyboard_values.size())
    {
        return;
    }
    std::unique_lock lock{m_mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = m_deviceStatus.keyboard_values[index];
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
    constexpr std::size_t KEYBOARD_KEYS_PER_BYTE = 8;
    u8 & entry = m_deviceStatus.keyboard_state.key[key_index / KEYBOARD_KEYS_PER_BYTE];
    const u8 mask = static_cast<u8>(1 << (key_index % KEYBOARD_KEYS_PER_BYTE));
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
    if (index >= m_deviceStatus.keyboard_modifier_values.size())
    {
        return;
    }
    std::unique_lock lock{m_mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = m_deviceStatus.keyboard_modifier_values[index];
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
        m_deviceStatus.keyboard_modifier_state.control.Assign(EitherPressed(m_deviceStatus.keyboard_modifier_values, KeyboardModifier::LeftControl, KeyboardModifier::RightControl));
        break;
    case KeyboardModifier::LeftShift:
    case KeyboardModifier::RightShift:
        m_deviceStatus.keyboard_modifier_state.shift.Assign(EitherPressed(m_deviceStatus.keyboard_modifier_values, KeyboardModifier::LeftShift, KeyboardModifier::RightShift));
        break;
    case KeyboardModifier::LeftAlt:
        m_deviceStatus.keyboard_modifier_state.left_alt.Assign(current_status.value);
        break;
    case KeyboardModifier::RightAlt:
        m_deviceStatus.keyboard_modifier_state.right_alt.Assign(current_status.value);
        break;
    case KeyboardModifier::LeftMeta:
    case KeyboardModifier::RightMeta:
        m_deviceStatus.keyboard_modifier_state.gui.Assign(EitherPressed(m_deviceStatus.keyboard_modifier_values, KeyboardModifier::LeftMeta, KeyboardModifier::RightMeta));
        break;
    case KeyboardModifier::CapsLock:
        m_deviceStatus.keyboard_modifier_state.caps_lock.Assign(current_status.value);
        break;
    case KeyboardModifier::ScrollLock:
        m_deviceStatus.keyboard_modifier_state.scroll_lock.Assign(current_status.value);
        break;
    case KeyboardModifier::NumLock:
        m_deviceStatus.keyboard_modifier_state.num_lock.Assign(current_status.value);
        break;
    case KeyboardModifier::Katakana:
        m_deviceStatus.keyboard_modifier_state.katakana.Assign(current_status.value);
        break;
    case KeyboardModifier::Hiragana:
        m_deviceStatus.keyboard_modifier_state.hiragana.Assign(current_status.value);
        break;
    case KeyboardModifier::NumKeyboardMods:
        break;
    }
}

void InputDevices::SetMouseButton(const CallbackStatus & callback, std::size_t index)
{
    if (index >= m_deviceStatus.mouse_button_values.size())
    {
        return;
    }
    std::unique_lock lock{m_mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = m_deviceStatus.mouse_button_values[index];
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
        m_deviceStatus.mouse_button_state.left.Assign(current_status.value);
        break;
    case MouseButton::Right:
        m_deviceStatus.mouse_button_state.right.Assign(current_status.value);
        break;
    case MouseButton::Middle:
        m_deviceStatus.mouse_button_state.middle.Assign(current_status.value);
        break;
    case MouseButton::Forward:
        m_deviceStatus.mouse_button_state.forward.Assign(current_status.value);
        break;
    case MouseButton::Back:
        m_deviceStatus.mouse_button_state.back.Assign(current_status.value);
        break;
    case MouseButton::NumMouseButtons:
        break;
    }
}

void InputDevices::SetMouseWheel(const CallbackStatus & callback, std::size_t index)
{
    if (index >= m_deviceStatus.mouse_wheel_values.size())
    {
        return;
    }
    std::unique_lock lock{m_mutex};
    const AnalogStatus analog_value = TransformToAnalog(callback);

    m_deviceStatus.mouse_wheel_values[index] = analog_value;

    switch ((MouseWheel)index)
    {
    case MouseWheel::X:
        m_deviceStatus.mouse_wheel_state.x = static_cast<s32>(analog_value.value);
        break;
    case MouseWheel::Y:
        m_deviceStatus.mouse_wheel_state.y = static_cast<s32>(analog_value.value);
        break;
    case MouseWheel::NumMouseWheels:
        break;
    }
}

void InputDevices::SetMousePosition(const CallbackStatus & callback)
{
    std::unique_lock lock{m_mutex};
    const TouchStatus touch_value = TransformToTouch(callback);

    m_deviceStatus.mouse_stick_value = touch_value;

    m_deviceStatus.mouse_position_state.x = touch_value.x.value;
    m_deviceStatus.mouse_position_state.y = touch_value.y.value;
}

void InputDevices::GetKeyboardState(InputKeyboardState & state) const
{
    std::scoped_lock lock{m_mutex};
    static_assert(sizeof(state.keys) == sizeof(m_deviceStatus.keyboard_state.key));
    std::memcpy(state.keys, m_deviceStatus.keyboard_state.key.data(), sizeof(state.keys));
    state.modifiers = m_deviceStatus.keyboard_modifier_state.raw;
}

void InputDevices::GetMouseState(InputMouseState & state) const
{
    std::scoped_lock lock{m_mutex};
    state.buttons = m_deviceStatus.mouse_button_state.raw;
    state.x = m_deviceStatus.mouse_position_state.x;
    state.y = m_deviceStatus.mouse_position_state.y;
    state.wheel_x = m_deviceStatus.mouse_wheel_state.x;
    state.wheel_y = m_deviceStatus.mouse_wheel_state.y;
}
