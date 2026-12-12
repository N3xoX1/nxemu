// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>

#include "device_interface.h"
#include "motion_input.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/param_package.h"
#include <nxemu-module-spec/input.h>

// Touch and motion of the console itself
class InputConsole
{
public:
    // The mouse and one device per touch screen finger
    static constexpr std::size_t MAX_TOUCH_DEVICES = 1 + INPUT_MAX_TOUCH_FINGERS;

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
        TouchStatus status{};
    };

    void ReloadInput();
    void SetTouchParams();
    void SetMotion(const CallbackStatus & callback);
    void SetTouch(const CallbackStatus & callback, std::size_t index);
    std::optional<std::size_t> GetIndexFromFingerId(std::size_t finger_id) const;
    std::optional<std::size_t> GetNextFreeIndex() const;

    f32 m_motionSensitivity{0.01f};

    std::array<Common::ParamPackage, 2> m_motionParams;
    std::array<Common::ParamPackage, MAX_TOUCH_DEVICES> m_touchParams;

    std::array<std::unique_ptr<InputDevice>, 2> m_motionDevices;
    std::array<std::unique_ptr<InputDevice>, MAX_TOUCH_DEVICES> m_touchDevices;

    mutable std::mutex m_mutex;

    // Data from the host input devices
    MotionStatus m_motionRawStatus{};
    MotionInput m_motionEmulated{};
    std::array<TouchStatus, MAX_TOUCH_DEVICES> m_touchValues{};

    // Data for the operating system
    InputConsoleState m_state{};
};
