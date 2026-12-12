// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "drivers/keyboard.h"
#include "yuzu_common/param_package.h"
#include <nxemu-module-spec/input.h>

constexpr PadIdentifier KEYBOARD_CODE_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};
constexpr PadIdentifier KEYBOARD_KEY_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 1,
    .pad = 0,
};
constexpr PadIdentifier KEYBOARD_MODIFIER_IDENTIFIER = {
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
    PreSetController(KEYBOARD_CODE_IDENTIFIER);
    PreSetController(KEYBOARD_KEY_IDENTIFIER);
    PreSetController(KEYBOARD_MODIFIER_IDENTIFIER);
}

void KeyboardDriver::PressKey(int key_code)
{
    SetButton(KEYBOARD_CODE_IDENTIFIER, key_code, true);
}

void KeyboardDriver::ReleaseKey(int key_code)
{
    SetButton(KEYBOARD_CODE_IDENTIFIER, key_code, false);
}

void KeyboardDriver::PressKeyboardKey(int key_index)
{
    if (key_index == (int)KeyboardKey::None)
    {
        return;
    }
    SetButton(KEYBOARD_KEY_IDENTIFIER, key_index, true);
}

void KeyboardDriver::ReleaseKeyboardKey(int key_index)
{
    if (key_index == (int)KeyboardKey::None)
    {
        return;
    }
    SetButton(KEYBOARD_KEY_IDENTIFIER, key_index, false);
}

void KeyboardDriver::SetKeyboardModifiers(int key_modifiers)
{
    for (int i = 0; i < 32; ++i)
    {
        bool key_value = ((key_modifiers >> i) & 0x1) != 0;
        SetButton(KEYBOARD_MODIFIER_IDENTIFIER, i, key_value);
        // Use the modifier to press the key button equivalent
        switch (i)
        {
        case (int)KeyboardModifier::LeftControl:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::LeftControlKey, key_value);
            break;
        case (int)KeyboardModifier::LeftShift:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::LeftShiftKey, key_value);
            break;
        case (int)KeyboardModifier::LeftAlt:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::LeftAltKey, key_value);
            break;
        case (int)KeyboardModifier::LeftMeta:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::LeftMetaKey, key_value);
            break;
        case (int)KeyboardModifier::RightControl:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::RightControlKey, key_value);
            break;
        case (int)KeyboardModifier::RightShift:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::RightShiftKey, key_value);
            break;
        case (int)KeyboardModifier::RightAlt:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::RightAltKey, key_value);
            break;
        case (int)KeyboardModifier::RightMeta:
            SetButton(KEYBOARD_KEY_IDENTIFIER, (int)KeyboardKey::RightMetaKey, key_value);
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
