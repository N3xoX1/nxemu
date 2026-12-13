// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "input_engine.h"

class TouchScreenDriver final : public InputEngine
{
public:
    explicit TouchScreenDriver(std::string input_engine_);

    void TouchMoved(float x, float y, std::size_t finger_id);

    void TouchPressed(float x, float y, std::size_t finger_id);

    void TouchReleased(std::size_t finger_id);

    void ClearActiveFlag();

    void ReleaseInactiveTouch();

    void ReleaseAllTouch();

private:
    struct FingerStatus
    {
        std::size_t finger_id{};
        bool is_enabled{};
        bool is_active{};
    };

    std::optional<std::size_t> GetIndexFromFingerId(std::size_t finger_id) const;

    std::optional<std::size_t> GetNextFreeIndex() const;

    std::array<FingerStatus, INPUT_MAX_TOUCH_FINGERS> m_fingers{};
};
