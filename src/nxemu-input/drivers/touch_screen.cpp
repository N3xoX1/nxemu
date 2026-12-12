// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "drivers/touch_screen.h"
#include "yuzu_common/param_package.h"

constexpr PadIdentifier TOUCH_SCREEN_IDENTIFIER = {
    .guid = Common::UUID{},
    .port = 0,
    .pad = 0,
};

TouchScreenDriver::TouchScreenDriver(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
    PreSetController(TOUCH_SCREEN_IDENTIFIER);
    ReleaseAllTouch();
}

void TouchScreenDriver::TouchMoved(float x, float y, std::size_t finger_id)
{
    const std::optional<std::size_t> index = GetIndexFromFingerId(finger_id);
    if (!index)
    {
        // Touch doesn't exist handle it as a new one
        TouchPressed(x, y, finger_id);
        return;
    }
    const std::size_t i = index.value();
    m_fingers[i].is_active = true;
    SetButton(TOUCH_SCREEN_IDENTIFIER, static_cast<int>(i), true);
    SetAxis(TOUCH_SCREEN_IDENTIFIER, static_cast<int>(i * 2), x);
    SetAxis(TOUCH_SCREEN_IDENTIFIER, static_cast<int>(i * 2 + 1), y);
}

void TouchScreenDriver::TouchPressed(float x, float y, std::size_t finger_id)
{
    if (GetIndexFromFingerId(finger_id))
    {
        // Touch already exist. Just update the data
        TouchMoved(x, y, finger_id);
        return;
    }
    const std::optional<std::size_t> index = GetNextFreeIndex();
    if (!index)
    {
        // No free entries. Ignore input
        return;
    }
    const std::size_t i = index.value();
    m_fingers[i].is_enabled = true;
    m_fingers[i].finger_id = finger_id;
    TouchMoved(x, y, finger_id);
}

void TouchScreenDriver::TouchReleased(std::size_t finger_id)
{
    const std::optional<std::size_t> index = GetIndexFromFingerId(finger_id);
    if (!index)
    {
        return;
    }
    const std::size_t i = index.value();
    m_fingers[i].is_enabled = false;
    SetButton(TOUCH_SCREEN_IDENTIFIER, static_cast<int>(i), false);
    SetAxis(TOUCH_SCREEN_IDENTIFIER, static_cast<int>(i * 2), 0.0f);
    SetAxis(TOUCH_SCREEN_IDENTIFIER, static_cast<int>(i * 2 + 1), 0.0f);
}

std::optional<std::size_t> TouchScreenDriver::GetIndexFromFingerId(std::size_t finger_id) const
{
    for (std::size_t index = 0; index < INPUT_MAX_TOUCH_FINGERS; ++index)
    {
        const FingerStatus & finger = m_fingers[index];
        if (!finger.is_enabled)
        {
            continue;
        }
        if (finger.finger_id == finger_id)
        {
            return index;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> TouchScreenDriver::GetNextFreeIndex() const
{
    for (std::size_t index = 0; index < INPUT_MAX_TOUCH_FINGERS; ++index)
    {
        if (!m_fingers[index].is_enabled)
        {
            return index;
        }
    }
    return std::nullopt;
}

void TouchScreenDriver::ClearActiveFlag()
{
    for (FingerStatus & finger : m_fingers)
    {
        finger.is_active = false;
    }
}

void TouchScreenDriver::ReleaseInactiveTouch()
{
    for (const FingerStatus & finger : m_fingers)
    {
        if (!finger.is_active)
        {
            TouchReleased(finger.finger_id);
        }
    }
}

void TouchScreenDriver::ReleaseAllTouch()
{
    for (const FingerStatus & finger : m_fingers)
    {
        if (finger.is_enabled)
        {
            TouchReleased(finger.finger_id);
        }
    }
}
