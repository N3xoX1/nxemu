// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "input_engine.h"

class KeyboardDriver final : public InputEngine
{
public:
    explicit KeyboardDriver(std::string input_engine_);

    void PressKey(int key_code);

    void ReleaseKey(int key_code);

    void PressKeyboardKey(int key_index);

    void ReleaseKeyboardKey(int key_index);

    void SetKeyboardModifiers(int key_modifiers);

    void ReleaseAllKeys();

    std::vector<Common::ParamPackage> GetInputDevices() const override;
};
