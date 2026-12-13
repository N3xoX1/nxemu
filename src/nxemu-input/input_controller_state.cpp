// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <yuzu_common/scope_exit.h>

#include "input_controller.h"
#include "input_converter.h"

namespace
{
constexpr s32 HID_JOYSTICK_MAX = 0x7fff;
constexpr s32 HID_TRIGGER_MAX = 0x7fff;
constexpr u32 TURBO_BUTTON_DELAY = 4;

// The Switch buttons each NativeButtonValues sets. Home and Screenshot aren't npad buttons, so SetButton handles them itself.
struct InputController_ButtonFlags
{
    NativeButtonValues button;
    SwitchHid_NpadButton npad;
    SwitchHid_DebugPadButton debug_pad;
    bool turbo_allowed;
};

constexpr std::array<InputController_ButtonFlags, (size_t)NativeButtonValues::NumButtons> NATIVE_BUTTON_FLAGS{{
    {NativeButtonValues::A, SwitchHid_NpadButton::A, SwitchHid_DebugPadButton::A, true},
    {NativeButtonValues::B, SwitchHid_NpadButton::B, SwitchHid_DebugPadButton::B, true},
    {NativeButtonValues::X, SwitchHid_NpadButton::X, SwitchHid_DebugPadButton::X, true},
    {NativeButtonValues::Y, SwitchHid_NpadButton::Y, SwitchHid_DebugPadButton::Y, true},
    {NativeButtonValues::LStick, SwitchHid_NpadButton::StickL, SwitchHid_DebugPadButton::None, false},
    {NativeButtonValues::RStick, SwitchHid_NpadButton::StickR, SwitchHid_DebugPadButton::None, false},
    {NativeButtonValues::L, SwitchHid_NpadButton::L, SwitchHid_DebugPadButton::L, true},
    {NativeButtonValues::R, SwitchHid_NpadButton::R, SwitchHid_DebugPadButton::R, true},
    {NativeButtonValues::ZL, SwitchHid_NpadButton::ZL, SwitchHid_DebugPadButton::ZL, true},
    {NativeButtonValues::ZR, SwitchHid_NpadButton::ZR, SwitchHid_DebugPadButton::ZR, true},
    {NativeButtonValues::Plus, SwitchHid_NpadButton::Plus, SwitchHid_DebugPadButton::Plus, false},
    {NativeButtonValues::Minus, SwitchHid_NpadButton::Minus, SwitchHid_DebugPadButton::Minus, false},
    {NativeButtonValues::DLeft, SwitchHid_NpadButton::Left, SwitchHid_DebugPadButton::Left, true},
    {NativeButtonValues::DUp, SwitchHid_NpadButton::Up, SwitchHid_DebugPadButton::Up, true},
    {NativeButtonValues::DRight, SwitchHid_NpadButton::Right, SwitchHid_DebugPadButton::Right, true},
    {NativeButtonValues::DDown, SwitchHid_NpadButton::Down, SwitchHid_DebugPadButton::Down, true},
    {NativeButtonValues::SLLeft, SwitchHid_NpadButton::LeftSL, SwitchHid_DebugPadButton::None, true},
    {NativeButtonValues::SRLeft, SwitchHid_NpadButton::LeftSR, SwitchHid_DebugPadButton::None, true},
    {NativeButtonValues::Home, SwitchHid_NpadButton::None, SwitchHid_DebugPadButton::None, false},
    {NativeButtonValues::Screenshot, SwitchHid_NpadButton::None, SwitchHid_DebugPadButton::None, false},
    {NativeButtonValues::SLRight, SwitchHid_NpadButton::RightSL, SwitchHid_DebugPadButton::None, true},
    {NativeButtonValues::SRRight, SwitchHid_NpadButton::RightSR, SwitchHid_DebugPadButton::None, true},
}};

constexpr bool NativeButtonFlagsInOrder()
{
    for (std::size_t index = 0; index < NATIVE_BUTTON_FLAGS.size(); ++index)
    {
        if (NATIVE_BUTTON_FLAGS[index].button != (NativeButtonValues)index)
        {
            return false;
        }
    }
    return true;
}
static_assert(NativeButtonFlagsInOrder(), "NATIVE_BUTTON_FLAGS must list every button in NativeButtonValues order");

template <typename Flags>
void AssignFlags(Flags & value, Flags flags, bool set)
{
    value = set ? (value | flags) : (value & ~flags);
}
} // namespace

void InputController::SetButton(const CallbackStatus & callback, std::size_t index, Common::UUID uuid)
{
    if (index >= m_controller.button_values.size())
    {
        return;
    }
    std::unique_lock lock{m_mutex};
    bool value_changed = false;
    const ButtonStatus new_status = TransformToButton(callback);
    ButtonStatus & current_status = m_controller.button_values[index];

    // Only read button values that have the same uuid or are pressed once
    if (current_status.uuid != uuid)
    {
        if (!new_status.value)
        {
            return;
        }
    }

    current_status.toggle = new_status.toggle;
    current_status.turbo = new_status.turbo;
    current_status.uuid = uuid;

    // Update button status with current
    if (!current_status.toggle)
    {
        current_status.locked = false;
        if (current_status.value != new_status.value)
        {
            current_status.value = new_status.value;
            value_changed = true;
        }
    }
    else
    {
        // Toggle button and lock status
        if (new_status.value && !current_status.locked)
        {
            current_status.locked = true;
            current_status.value = !current_status.value;
            value_changed = true;
        }

        // Unlock button ready for next press
        if (!new_status.value && current_status.locked)
        {
            current_status.locked = false;
        }
    }

    if (!value_changed)
    {
        return;
    }

    const InputController_ButtonFlags & flags = NATIVE_BUTTON_FLAGS[index];
    AssignFlags(m_controller.npad_button_state.raw, flags.npad, current_status.value);
    AssignFlags(m_controller.debug_pad_button_state, flags.debug_pad, current_status.value);
    if (flags.button == NativeButtonValues::Home)
    {
        m_controller.home = current_status.value;
    }
    if (flags.button == NativeButtonValues::Screenshot)
    {
        m_controller.capture = current_status.value;
    }

    lock.unlock();
    TriggerOnChange(ControllerTriggerType::Button);
}

void InputController::SetStick(const CallbackStatus & callback, std::size_t index, Common::UUID uuid)
{
    if (index >= (sizeof(m_controller.stick_values.status) / sizeof(m_controller.stick_values.status[0])))
    {
        return;
    }
    auto trigger_guard = SCOPE_GUARD
    {
        TriggerOnChange(ControllerTriggerType::Stick);
    };
    std::scoped_lock lock{m_mutex};
    const StickStatus stick_value = TransformToStick(callback);

    // Only read stick values that have the same uuid or are over the threshold to avoid flapping
    if (memcmp(&m_controller.stick_values.status[index].uuid, uuid.uuid.data(), uuid.uuid.size()) != 0)
    {
        if (!stick_value.down && !stick_value.up && !stick_value.left && !stick_value.right)
        {
            trigger_guard.Cancel();
            return;
        }
    }

    m_controller.stick_values.status[index] = stick_value;
    memcpy(m_controller.stick_values.status[index].uuid, uuid.uuid.data(), uuid.uuid.size());

    const InputStick stick{
        .x = static_cast<s32>(m_controller.stick_values.status[index].x.value * HID_JOYSTICK_MAX),
        .y = static_cast<s32>(m_controller.stick_values.status[index].y.value * HID_JOYSTICK_MAX),
    };

    switch ((NativeAnalogValues)index)
    {
    case NativeAnalogValues::LStick:
        m_controller.left_stick = stick;
        m_controller.npad_button_state.stick_l_left.Assign(m_controller.stick_values.status[index].left);
        m_controller.npad_button_state.stick_l_up.Assign(m_controller.stick_values.status[index].up);
        m_controller.npad_button_state.stick_l_right.Assign(m_controller.stick_values.status[index].right);
        m_controller.npad_button_state.stick_l_down.Assign(m_controller.stick_values.status[index].down);
        break;
    case NativeAnalogValues::RStick:
        m_controller.right_stick = stick;
        m_controller.npad_button_state.stick_r_left.Assign(m_controller.stick_values.status[index].left);
        m_controller.npad_button_state.stick_r_up.Assign(m_controller.stick_values.status[index].up);
        m_controller.npad_button_state.stick_r_right.Assign(m_controller.stick_values.status[index].right);
        m_controller.npad_button_state.stick_r_down.Assign(m_controller.stick_values.status[index].down);
        break;
    case NativeAnalogValues::NumAnalogs:
        break;
    }
}

void InputController::SetMotion(const CallbackStatus & callback, std::size_t index)
{
    if (index >= m_controller.motion_values.size())
    {
        return;
    }
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::Motion);
    };
    std::scoped_lock lock{m_mutex};
    MotionStatus & raw_status = m_controller.motion_values[index].raw_status;
    MotionInput & emulated = m_controller.motion_values[index].emulated;

    raw_status = TransformToMotion(callback);
    emulated.SetAcceleration(vec3f_t{
        raw_status.accel.x.value,
        raw_status.accel.y.value,
        raw_status.accel.z.value,
    });
    emulated.SetGyroscope(vec3f_t{
        raw_status.gyro.x.value,
        raw_status.gyro.y.value,
        raw_status.gyro.z.value,
    });
    emulated.SetUserGyroThreshold(raw_status.gyro.x.properties.threshold);
    emulated.UpdateRotation(raw_status.delta_timestamp);
    emulated.UpdateOrientation(raw_status.delta_timestamp);

    UpdateMotionState(index);
}

void InputController::UpdateMotionState(std::size_t index)
{
    const MotionInput & emulated = m_controller.motion_values[index].emulated;
    ControllerMotion & motion = m_controller.motion_state.motion[index];
    motion.accel = emulated.GetAcceleration();
    motion.gyro = emulated.GetGyroscope();
    motion.rotation = emulated.GetRotations();
    motion.euler = emulated.GetEulerAngles();
    const std::array<vec3f_t, 3> orientation = emulated.GetOrientation();
    std::memcpy(&motion.orientation, orientation.data(), sizeof(motion.orientation));
    motion.atRest = !emulated.IsMoving(m_motionSensitivity);
}

void InputController::SetTrigger(const CallbackStatus & callback, std::size_t index, Common::UUID uuid)
{
    if (index >= m_controller.trigger_values.size())
    {
        return;
    }
    auto trigger_guard = SCOPE_GUARD
    {
        TriggerOnChange(ControllerTriggerType::Trigger);
    };
    std::scoped_lock lock{m_mutex};
    const TriggerStatus trigger_value = TransformToTrigger(callback);

    // Only read trigger values that have the same uuid or are pressed once
    if (m_controller.trigger_values[index].uuid != uuid)
    {
        if (!trigger_value.pressed.value)
        {
            trigger_guard.Cancel();
            return;
        }
    }

    m_controller.trigger_values[index] = trigger_value;
    m_controller.trigger_values[index].uuid = uuid;

    // Only GameCube controllers use the analog triggers, the operating system picks them
    const TriggerStatus & trigger = m_controller.trigger_values[index];
    switch ((PadTrigger)index)
    {
    case PadTrigger::LTrigger:
        m_controller.left_trigger = static_cast<s32>(trigger.analog.value * HID_TRIGGER_MAX);
        m_controller.left_trigger_pressed = trigger.pressed.value;
        break;
    case PadTrigger::RTrigger:
        m_controller.right_trigger = static_cast<s32>(trigger.analog.value * HID_TRIGGER_MAX);
        m_controller.right_trigger_pressed = trigger.pressed.value;
        break;
    case PadTrigger::NumTriggers:
        break;
    }
}

void InputController::SetColors(const CallbackStatus & callback, std::size_t index)
{
    if (index >= m_controller.color_values.size())
    {
        return;
    }
    auto trigger_guard = SCOPE_GUARD
    {
        TriggerOnChange(ControllerTriggerType::Color);
    };
    std::scoped_lock lock{m_mutex};
    m_controller.color_values[index] = TransformToColor(callback);

    if (m_controller.color_values[index].body == 0)
    {
        trigger_guard.Cancel();
    }
}

void InputController::SetBattery(const CallbackStatus & callback, std::size_t index)
{
    if (index >= m_controller.battery_values.size())
    {
        return;
    }
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::Battery);
    };
    std::scoped_lock lock{m_mutex};
    m_controller.battery_values[index] = TransformToBattery(callback);

    bool is_charging = false;
    bool is_powered = false;
    SwitchHid_NpadBatteryLevel battery_level = SwitchHid_NpadBatteryLevel::Empty;
    switch (m_controller.battery_values[index])
    {
    case BatteryLevel::Charging:
        is_charging = true;
        is_powered = true;
        battery_level = SwitchHid_NpadBatteryLevel::Full;
        break;
    case BatteryLevel::Medium:
        battery_level = SwitchHid_NpadBatteryLevel::High;
        break;
    case BatteryLevel::Low:
        battery_level = SwitchHid_NpadBatteryLevel::Low;
        break;
    case BatteryLevel::Critical:
        battery_level = SwitchHid_NpadBatteryLevel::Critical;
        break;
    case BatteryLevel::Empty:
        battery_level = SwitchHid_NpadBatteryLevel::Empty;
        break;
    case BatteryLevel::None:
    case BatteryLevel::Full:
    default:
        is_powered = true;
        battery_level = SwitchHid_NpadBatteryLevel::Full;
        break;
    }

    m_controller.battery_state[index] = {
        .is_powered = is_powered,
        .is_charging = is_charging,
        .battery_level = static_cast<uint32_t>(battery_level),
    };
}

void InputController::SetCamera(const CallbackStatus & callback)
{
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::IrSensor);
    };
    std::scoped_lock lock{m_mutex};
    m_controller.camera_values = TransformToCamera(callback);
    m_controller.camera_sample++;
}

void InputController::SetRingAnalog(const CallbackStatus & callback)
{
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::RingController);
    };
    std::scoped_lock lock{m_mutex};
    const StickStatus force_value = TransformToStick(callback);
    m_controller.ring_force = force_value.x.value;
}

void InputController::SetNfc(const CallbackStatus & callback)
{
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::Nfc);
    };
    std::scoped_lock lock{m_mutex};
    m_controller.nfc_values = TransformToNfc(callback);
}

void InputController::GetState(InputControllerState & state) const
{
    std::scoped_lock lock{m_mutex};
    state.npad_buttons = static_cast<uint64_t>(m_controller.npad_button_state.raw & GetTurboButtonMask());
    state.debug_pad_buttons = static_cast<uint32_t>(m_controller.debug_pad_button_state);
    state.home = m_controller.home;
    state.capture = m_controller.capture;
    state.left_stick = m_controller.left_stick;
    state.right_stick = m_controller.right_stick;
    state.left_trigger = m_controller.left_trigger;
    state.right_trigger = m_controller.right_trigger;
    state.left_trigger_pressed = m_controller.left_trigger_pressed;
    state.right_trigger_pressed = m_controller.right_trigger_pressed;
    static_assert(sizeof(state.motion) == sizeof(m_controller.motion_state.motion));
    std::memcpy(state.motion, m_controller.motion_state.motion, sizeof(state.motion));
    for (std::size_t index = 0; index < m_controller.color_values.size(); ++index)
    {
        state.colors[index] = m_controller.color_values[index];
    }
    for (std::size_t index = 0; index < m_controller.battery_state.size(); ++index)
    {
        state.battery[index] = m_controller.battery_state[index];
    }
    state.ring_force = m_controller.ring_force;
}

uint32_t InputController::GetCameraData(uint64_t & sample, InputCameraFormat & format, uint8_t * data, uint32_t dataSize) const
{
    std::scoped_lock lock{m_mutex};
    sample = m_controller.camera_sample;
    format = m_controller.camera_values.format;
    const std::vector<u8> & camera_data = m_controller.camera_values.data;
    if (data != nullptr)
    {
        std::memcpy(data, camera_data.data(), std::min<std::size_t>(dataSize, camera_data.size()));
    }
    return static_cast<uint32_t>(camera_data.size());
}

void InputController::GetNfcStatus(InputNfcStatus & status) const
{
    std::scoped_lock lock{m_mutex};
    status = m_controller.nfc_values;
}

void InputController::SetGyroscopeZeroDriftMode(InputGyroscopeZeroDriftMode mode)
{
    std::scoped_lock lock{m_mutex};
    for (ControllerMotionInfo & motion : m_controller.motion_values)
    {
        switch (mode)
        {
        case InputGyroscopeZeroDriftMode::Loose:
            m_motionSensitivity = MotionInput::AT_REST_THRESHOLD_LOOSE;
            motion.emulated.SetGyroThreshold(MotionInput::GYRO_THRESHOLD_LOOSE);
            break;
        case InputGyroscopeZeroDriftMode::Tight:
            m_motionSensitivity = MotionInput::AT_REST_THRESHOLD_TIGHT;
            motion.emulated.SetGyroThreshold(MotionInput::GYRO_THRESHOLD_TIGHT);
            break;
        case InputGyroscopeZeroDriftMode::Standard:
        default:
            m_motionSensitivity = MotionInput::AT_REST_THRESHOLD_STANDARD;
            motion.emulated.SetGyroThreshold(MotionInput::GYRO_THRESHOLD_STANDARD);
            break;
        }
    }
}

void InputController::GetButtonsStatus(button_status_t * buttons, uint32_t num_buttons) const
{
    if (buttons == nullptr || num_buttons == 0)
    {
        return;
    }

    std::scoped_lock lock{m_mutex};
    const uint32_t toCopy = std::min(num_buttons, (uint32_t)m_controller.button_values.size());
    for (uint32_t i = 0; i < toCopy; ++i)
    {
        const ButtonStatus & src = m_controller.button_values[i];
        button_status_t & dst = buttons[i];

        std::memcpy(dst.uuid, &src.uuid, sizeof(dst.uuid));
        dst.value = src.value;
        dst.inverted = src.inverted;
        dst.toggle = src.toggle;
        dst.turbo = src.turbo;
        dst.locked = src.locked;
    }
}

SticksValues InputController::GetSticksValues() const
{
    std::scoped_lock lock{m_mutex};
    return m_controller.stick_values;
}

void InputController::StatusUpdate()
{
    m_turboButtonState = (m_turboButtonState + 1) % (TURBO_BUTTON_DELAY * 2);

    std::array<bool, (size_t)NativeMotionValues::NumMotions> force_update{};
    {
        std::scoped_lock lock{m_mutex};
        for (std::size_t index = 0; index < force_update.size(); ++index)
        {
            force_update[index] = m_controller.motion_values[index].raw_status.force_update;
        }
    }

    // Some drivers like key motion need constant refreshing
    for (std::size_t index = 0; index < m_motionDevices.size(); ++index)
    {
        const InputDevicePtr & device = m_motionDevices[index];
        if (!force_update[index])
        {
            continue;
        }
        if (!device)
        {
            continue;
        }
        device->ForceUpdate();
    }
}

SwitchHid_NpadButton InputController::GetTurboButtonMask() const
{
    // Apply no mask when disabled
    if (m_turboButtonState < TURBO_BUTTON_DELAY)
    {
        return SwitchHid_NpadButton::All;
    }

    SwitchHid_NpadButton turbo_buttons = SwitchHid_NpadButton::None;
    for (std::size_t index = 0; index < m_controller.button_values.size(); ++index)
    {
        if (m_controller.button_values[index].turbo && NATIVE_BUTTON_FLAGS[index].turbo_allowed)
        {
            turbo_buttons |= NATIVE_BUTTON_FLAGS[index].npad;
        }
    }
    return ~turbo_buttons;
}
