// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "drivers/keyboard.h"
#include "yuzu_common/param_package.h"
#include <nxemu-module-spec/input.h>

constexpr PadIdentifier key_identifier = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};
constexpr PadIdentifier keyboard_key_identifier = {
    .guid = Common::UUID{},
    .port = 1,
    .pad = 0,
};
constexpr PadIdentifier keyboard_modifier_identifier = {
    .guid = Common::UUID{},
    .port = 1,
    .pad = 1,
};

KeyboardDriver::KeyboardDriver(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
    // Keyboard is broken into 3 different sets:
    // key: Unfiltered intended for controllers.
    // keyboard_key: KeyboardKey values used for keyboard emulation.
    // keyboard_modifier: KeyboardModifier values used for keyboard emulation.
    PreSetController(key_identifier);
    PreSetController(keyboard_key_identifier);
    PreSetController(keyboard_modifier_identifier);
}

void KeyboardDriver::PressKey(int key_code)
{
    SetButton(key_identifier, key_code, true);
}

void KeyboardDriver::ReleaseKey(int key_code)
{
    SetButton(key_identifier, key_code, false);
}

void KeyboardDriver::PressKeyboardKey(int key_index)
{
    if (key_index == (int)KeyboardKey::None)
    {
        return;
    }
    SetButton(keyboard_key_identifier, key_index, true);
}

void KeyboardDriver::ReleaseKeyboardKey(int key_index)
{
    if (key_index == (int)KeyboardKey::None)
    {
        return;
    }
    SetButton(keyboard_key_identifier, key_index, false);
}

void KeyboardDriver::SetKeyboardModifiers(int key_modifiers)
{
    for (int i = 0; i < 32; ++i)
    {
        bool key_value = ((key_modifiers >> i) & 0x1) != 0;
        SetButton(keyboard_modifier_identifier, i, key_value);
        // Use the modifier to press the key button equivalent
        switch (i)
        {
        case (int)KeyboardModifier::LeftControl:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::LeftControlKey, key_value);
            break;
        case (int)KeyboardModifier::LeftShift:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::LeftShiftKey, key_value);
            break;
        case (int)KeyboardModifier::LeftAlt:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::LeftAltKey, key_value);
            break;
        case (int)KeyboardModifier::LeftMeta:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::LeftMetaKey, key_value);
            break;
        case (int)KeyboardModifier::RightControl:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::RightControlKey, key_value);
            break;
        case (int)KeyboardModifier::RightShift:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::RightShiftKey, key_value);
            break;
        case (int)KeyboardModifier::RightAlt:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::RightAltKey, key_value);
            break;
        case (int)KeyboardModifier::RightMeta:
            SetButton(keyboard_key_identifier, (int)KeyboardKey::RightMetaKey, key_value);
            break;
        default:
            // Other modifier keys should be pressed with PressKey since they stay enabled until
            // next press
            break;
        }
    }
}

void KeyboardDriver::ReleaseAllKeys()
{
    ResetButtonState();
}

std::vector<Common::ParamPackage> KeyboardDriver::GetInputDevices() const
{
    std::vector<Common::ParamPackage> devices;
    devices.emplace_back(Common::ParamPackage{
        {"engine", GetEngineName()},
        {"display", "Keyboard Only"},
    });
    return devices;
}
