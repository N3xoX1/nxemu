// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <thread>

#include "input_engine.h"
#include "yuzu_common/polyfill_thread.h"
#include "yuzu_common/vector_math.h"

enum class HostMouseButton
{
    Left,
    Right,
    Wheel,
    Backward,
    Forward,
    Task,
    Extra,
    Undefined,
};

class MouseDriver final : public InputEngine
{
public:
    explicit MouseDriver(std::string input_engine_);

    void Move(int x, int y, int center_x, int center_y);

    void MouseMove(f32 touch_x, f32 touch_y);

    void TouchMove(f32 touch_x, f32 touch_y);

    void PressButton(int x, int y, HostMouseButton button);

    void PressMouseButton(HostMouseButton button);

    void PressTouchButton(f32 touch_x, f32 touch_y, HostMouseButton button);

    void ReleaseButton(HostMouseButton button);

    void MouseWheelChange(int x, int y);

    void ReleaseAllButtons();

    std::vector<Common::ParamPackage> GetInputDevices() const override;
    AnalogMapping GetAnalogMappingForDevice(const IParamPackage & params) override;
    ButtonNames GetUIName(const IParamPackage & params) const override;

private:
    void UpdateThread(std::stop_token stop_token);
    void UpdateStickInput();
    void UpdateMotionInput();

    bool IsMousePanningEnabled();

    ButtonNames GetUIButtonName(const IParamPackage & params) const;

    Common::Vec2<int> m_mouseOrigin;
    Common::Vec2<int> m_lastMousePosition;
    Common::Vec2<float> m_lastMouseChange;
    Common::Vec3<float> m_lastMotionChange;
    Common::Vec2<int> m_wheelPosition;
    bool m_buttonPressed;
    std::jthread m_updateThread;
};
