// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>

#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/input.h"
#include "yuzu_common/param_package.h"
#include "yuzu_hid_core/hid_types.h"
#include <nxemu-module-spec/input.h>

namespace InputModule {
using KeyboardDevices = std::array<std::unique_ptr<Common::Input::InputDevice>, (size_t)::KeyboardKey::NumKeyboardKeys>;
using KeyboardModifierDevices = std::array<std::unique_ptr<Common::Input::InputDevice>, (size_t)::KeyboardModifier::NumKeyboardMods>;
using MouseButtonDevices = std::array<std::unique_ptr<Common::Input::InputDevice>, (size_t)::MouseButton::NumMouseButtons>;
using MouseWheelDevices = std::array<std::unique_ptr<Common::Input::InputDevice>, (size_t)::MouseWheel::NumMouseWheels>;
using MouseStickDevice = std::unique_ptr<Common::Input::InputDevice>;

using KeyboardValues = std::array<Common::Input::ButtonStatus, (size_t)::KeyboardKey::NumKeyboardKeys>;
using KeyboardModifierValues = std::array<Common::Input::ButtonStatus, (size_t)::KeyboardModifier::NumKeyboardMods>;
using MouseButtonValues = std::array<Common::Input::ButtonStatus, (size_t)::MouseButton::NumMouseButtons>;
using MouseWheelValues = std::array<AnalogStatus, (size_t)::MouseWheel::NumMouseWheels>;
using MouseStickValue = Common::Input::TouchStatus;

struct MousePosition {
    f32 x;
    f32 y;
};

struct DeviceStatus {
    // Data from input_common
    KeyboardValues keyboard_values{};
    KeyboardModifierValues keyboard_moddifier_values{};
    MouseButtonValues mouse_button_values{};
    MouseWheelValues mouse_wheel_values{};
    MouseStickValue mouse_stick_value{};

    // Data for the operating system
    Core::HID::KeyboardKey keyboard_state{};
    Core::HID::KeyboardModifier keyboard_moddifier_state{};
    Core::HID::MouseButton mouse_button_state{};
    MousePosition mouse_position_state{};
    Core::HID::AnalogStickState mouse_wheel_state{};
};

// The host keyboard and mouse, as reported to games
class InputDevices {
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

    void GetKeyboardState(InputKeyboardState& state) const;
    void GetMouseState(InputMouseState& state) const;

private:
    /// Helps assigning a value to keyboard_state
    void UpdateKey(std::size_t key_index, bool status);

    void SetKeyboardButton(const Common::Input::CallbackStatus& callback, std::size_t index);
    void SetKeyboardModifier(const Common::Input::CallbackStatus& callback, std::size_t index);
    void SetMouseButton(const Common::Input::CallbackStatus& callback, std::size_t index);
    void SetMouseWheel(const Common::Input::CallbackStatus& callback, std::size_t index);
    void SetMousePosition(const Common::Input::CallbackStatus& callback);

    KeyboardDevices keyboard_devices;
    KeyboardModifierDevices keyboard_modifier_devices;
    MouseButtonDevices mouse_button_devices;
    MouseWheelDevices mouse_wheel_devices;
    MouseStickDevice mouse_stick_device;

    mutable std::mutex mutex;

    // Stores the current status of all external device input
    DeviceStatus device_status;
};

} // namespace InputModule
