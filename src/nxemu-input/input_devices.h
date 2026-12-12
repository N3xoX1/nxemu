// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>

#include "device_interface.h"
#include "switch_hid_types.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/param_package.h"
#include <nxemu-module-spec/input.h>

using KeyboardDevices = std::array<std::unique_ptr<InputDevice>, (size_t)KeyboardKey::NumKeyboardKeys>;
using KeyboardModifierDevices = std::array<std::unique_ptr<InputDevice>, (size_t)KeyboardModifier::NumKeyboardMods>;
using MouseButtonDevices = std::array<std::unique_ptr<InputDevice>, (size_t)MouseButton::NumMouseButtons>;
using MouseWheelDevices = std::array<std::unique_ptr<InputDevice>, (size_t)MouseWheel::NumMouseWheels>;
using MouseStickDevice = std::unique_ptr<InputDevice>;

using KeyboardValues = std::array<ButtonStatus, (size_t)KeyboardKey::NumKeyboardKeys>;
using KeyboardModifierValues = std::array<ButtonStatus, (size_t)KeyboardModifier::NumKeyboardMods>;
using MouseButtonValues = std::array<ButtonStatus, (size_t)MouseButton::NumMouseButtons>;
using MouseWheelValues = std::array<AnalogStatus, (size_t)MouseWheel::NumMouseWheels>;
using MouseStickValue = TouchStatus;

struct MousePosition
{
    f32 x;
    f32 y;
};

struct DeviceStatus
{
    // Data from the host input devices
    KeyboardValues keyboard_values{};
    KeyboardModifierValues keyboard_modifier_values{};
    MouseButtonValues mouse_button_values{};
    MouseWheelValues mouse_wheel_values{};
    MouseStickValue mouse_stick_value{};

    // Data for the operating system
    SwitchHid_KeyboardKey keyboard_state{};
    SwitchHid_KeyboardModifier keyboard_modifier_state{};
    SwitchHid_MouseButton mouse_button_state{};
    MousePosition mouse_position_state{};
    SwitchHid_AnalogStickState mouse_wheel_state{};
};

// The host keyboard and mouse, as reported to games
class InputDevices
{
public:
    InputDevices();
    ~InputDevices();

    YUZU_NON_COPYABLE(InputDevices);
    YUZU_NON_MOVEABLE(InputDevices);

    /// Removes all callbacks created from input devices
    void UnloadInput();

    /// Reload all input devices
    void ReloadInput();

    /// Overrides current mapped devices with the stored configuration and reloads all input devices
    void ReloadFromSettings();

    void GetKeyboardState(InputKeyboardState & state) const;
    void GetMouseState(InputMouseState & state) const;

private:
    /// Helps assigning a value to keyboard_state
    void UpdateKey(std::size_t key_index, bool status);

    void SetKeyboardButton(const CallbackStatus & callback, std::size_t index);
    void SetKeyboardModifier(const CallbackStatus & callback, std::size_t index);
    void SetMouseButton(const CallbackStatus & callback, std::size_t index);
    void SetMouseWheel(const CallbackStatus & callback, std::size_t index);
    void SetMousePosition(const CallbackStatus & callback);

    KeyboardDevices m_keyboardDevices;
    KeyboardModifierDevices m_keyboardModifierDevices;
    MouseButtonDevices m_mouseButtonDevices;
    MouseWheelDevices m_mouseWheelDevices;
    MouseStickDevice m_mouseStickDevice;

    mutable std::mutex m_mutex;

    // Stores the current status of all external device input
    DeviceStatus m_deviceStatus;
};
