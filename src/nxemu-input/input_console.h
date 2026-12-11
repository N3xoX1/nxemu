// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>

#include "motion_input.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "input_common/input.h"
#include "yuzu_common/param_package.h"
#include <nxemu-module-spec/input.h>

namespace InputModule
{
// Touch and motion of the console itself
class InputConsole
{
public:
    // The mouse and one device per touch screen finger
    static constexpr std::size_t MaxTouchDevices = 1 + INPUT_MAX_TOUCH_FINGERS;

    InputConsole();
    ~InputConsole();

    YUZU_NON_COPYABLE(InputConsole);
    YUZU_NON_MOVEABLE(InputConsole);

    /// Removes all callbacks created from input devices
    void UnloadInput();

    /// Overrides current mapped devices with the stored configuration and reloads all input devices
    void ReloadFromSettings();

    /// Returns the latest motion and touch state of the console
    void GetState(InputConsoleState & state) const;

private:
    struct TouchValue
    {
        Common::Input::TouchStatus status{};
    };

    void ReloadInput();
    void SetTouchParams();
    void SetMotion(const Common::Input::CallbackStatus & callback);
    void SetTouch(const Common::Input::CallbackStatus & callback, std::size_t index);
    std::optional<std::size_t> GetIndexFromFingerId(std::size_t finger_id) const;
    std::optional<std::size_t> GetNextFreeIndex() const;

    f32 motion_sensitivity{0.01f};

    std::array<Common::ParamPackage, 2> motion_params;
    std::array<Common::ParamPackage, MaxTouchDevices> touch_params;

    std::array<std::unique_ptr<Common::Input::InputDevice>, 2> motion_devices;
    std::array<std::unique_ptr<Common::Input::InputDevice>, MaxTouchDevices> touch_devices;

    mutable std::mutex mutex;

    // Data from input_common
    Common::Input::MotionStatus motion_raw_status{};
    MotionInput motion_emulated{};
    std::array<Common::Input::TouchStatus, MaxTouchDevices> touch_values{};

    // Data for the operating system
    InputConsoleState state{};
};
} // namespace InputModule
