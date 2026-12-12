// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <yuzu_common/scope_exit.h>

#include "input_controller.h"
#include "input_converter.h"
#include "input_settings.h"
#include "yuzu_common/polyfill_ranges.h"

namespace
{
constexpr s32 HID_JOYSTICK_MAX = 0x7fff;
constexpr s32 HID_TRIGGER_MAX = 0x7fff;
constexpr u32 TURBO_BUTTON_DELAY = 4;
// Identifies input from the virtual gamepad
constexpr Common::UUID VIRTUAL_GAMEPAD_UUID = Common::UUID{{0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x7, 0xFF, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0}};

// Output device slots
constexpr std::size_t OUTPUT_DEVICE_LEFT = 0;
constexpr std::size_t OUTPUT_DEVICE_RIGHT = 1;
constexpr std::size_t OUTPUT_DEVICE_VIRTUAL_NFC = 2;
constexpr std::size_t OUTPUT_DEVICE_ANDROID = 3;

void UpdateMotionState(ControllerMotion & motion, const MotionInput & emulated, f32 sensitivity)
{
    motion.accel = emulated.GetAcceleration();
    motion.gyro = emulated.GetGyroscope();
    motion.rotation = emulated.GetRotations();
    motion.euler = emulated.GetEulerAngles();
    const std::array<vec3f_t, 3> orientation = emulated.GetOrientation();
    std::memcpy(&motion.orientation, orientation.data(), sizeof(motion.orientation));
    motion.atRest = !emulated.IsMoving(sensitivity);
}
} // namespace

InputController::InputController(uint32_t player_index_) :
    m_playerIndex(player_index_),
    m_hasVirtualDevices(player_index_ == 0 || player_index_ == INPUT_PLAYER_HANDHELD)
{
}

InputController::~InputController() = default;

void InputController::GetPlayerConfig(InputPlayerConfig & config) const
{
    const InputPlayer & player = inputSettings.players[m_playerIndex];
    config.connected = player.connected;
    config.controller_type = player.controller_type;
    config.body_color_left = player.body_color_left;
    config.body_color_right = player.body_color_right;
    config.button_color_left = player.button_color_left;
    config.button_color_right = player.button_color_right;
}

void InputController::SetPlayerConfig(const InputPlayerConfig & config)
{
    InputPlayer & player = inputSettings.players[m_playerIndex];
    player.connected = config.connected;
    player.controller_type = config.controller_type;
    player.body_color_left = config.body_color_left;
    player.body_color_right = config.body_color_right;
    player.button_color_left = config.button_color_left;
    player.button_color_right = config.button_color_right;
}

void InputController::ReloadFromSettings()
{
    const InputPlayer & player = inputSettings.players[m_playerIndex];

    for (std::size_t index = 0; index < player.buttons.size(); ++index)
    {
        m_buttonParams[index] = Common::ParamPackage(player.buttons[index]);
    }
    for (std::size_t index = 0; index < player.analogs.size(); ++index)
    {
        m_stickParams[index] = Common::ParamPackage(player.analogs[index]);
    }
    for (std::size_t index = 0; index < player.motions.size(); ++index)
    {
        m_motionParams[index] = Common::ParamPackage(player.motions[index]);
    }

    {
        std::scoped_lock lock{m_mutex};
        m_controller.color_values = {};
    }

    m_ringParams[0] = Common::ParamPackage(inputSettings.ringcon_analogs);

    // Disable special features before reloading the devices
    if (m_controller.right_polling_mode != InputPollingMode::Active)
    {
        SetPollingMode(InputDeviceIndex::Right, InputPollingMode::Active);
    }

    ReloadInput();
}

void InputController::SaveCurrentConfig()
{
    InputPlayer & player = inputSettings.players[m_playerIndex];
    for (std::size_t index = 0; index < player.buttons.size(); ++index)
    {
        player.buttons[index] = m_buttonParams[index].Serialize();
    }
    for (std::size_t index = 0; index < player.analogs.size(); ++index)
    {
        player.analogs[index] = m_stickParams[index].Serialize();
    }
    for (std::size_t index = 0; index < player.motions.size(); ++index)
    {
        player.motions[index] = m_motionParams[index].Serialize();
    }
    if (m_playerIndex == 0)
    {
        inputSettings.ringcon_analogs = m_ringParams[0].Serialize();
    }
}

void InputController::LoadDevices()
{
    // TODO(german77): Use more buttons to detect the correct device
    const Common::ParamPackage & left_joycon = m_buttonParams[(size_t)NativeButtonValues::DRight];
    const Common::ParamPackage & right_joycon = m_buttonParams[(size_t)NativeButtonValues::A];

    // Triggers for GC controllers
    m_triggerParams[(size_t)PadTrigger::LTrigger] = m_buttonParams[(size_t)NativeButtonValues::ZL];
    m_triggerParams[(size_t)PadTrigger::RTrigger] = m_buttonParams[(size_t)NativeButtonValues::ZR];

    m_colorParams[0] = left_joycon;
    m_colorParams[1] = right_joycon;
    m_colorParams[0].Set("color", true);
    m_colorParams[1].Set("color", true);

    m_batteryParams[0] = left_joycon;
    m_batteryParams[1] = right_joycon;
    m_batteryParams[0].Set("battery", true);
    m_batteryParams[1].Set("battery", true);

    m_cameraParams[0] = right_joycon;
    m_cameraParams[0].Set("camera", true);
    m_nfcParams[1] = right_joycon;
    m_nfcParams[1].Set("nfc", true);

    // Only map virtual devices to the first controller
    if (m_hasVirtualDevices)
    {
        m_nfcParams[0] = Common::ParamPackage{"engine:virtual_amiibo,nfc:1"};
#ifndef ANDROID
        m_ringParams[1] = Common::ParamPackage{"engine:joycon,axis_x:100,axis_y:101"};
#else
        m_androidParams = Common::ParamPackage{"engine:android,port:100"};
#endif
    }

    m_outputParams[OUTPUT_DEVICE_LEFT] = left_joycon;
    m_outputParams[OUTPUT_DEVICE_RIGHT] = right_joycon;
    m_outputParams[OUTPUT_DEVICE_VIRTUAL_NFC] = m_nfcParams[0];
    m_outputParams[OUTPUT_DEVICE_ANDROID] = m_androidParams;
    for (Common::ParamPackage & param : m_outputParams)
    {
        param.Set("output", true);
    }

    LoadVirtualGamepadParams();

    std::ranges::transform(m_buttonParams, m_buttonDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_stickParams, m_stickDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_motionParams, m_motionDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_triggerParams, m_triggerDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_batteryParams, m_batteryDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_colorParams, m_colorDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_cameraParams, m_cameraDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_ringParams, m_ringAnalogDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_nfcParams, m_nfcDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_outputParams, m_outputDevices.begin(), CreateOutputDevice);

    // Initialize virtual gamepad devices
    std::ranges::transform(m_virtualButtonParams, m_virtualButtonDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_virtualStickParams, m_virtualStickDevices.begin(), CreateInputDevice);
    std::ranges::transform(m_virtualMotionParams, m_virtualMotionDevices.begin(), CreateInputDevice);
}

void InputController::LoadVirtualGamepadParams()
{
    Common::ParamPackage common_params{};
    common_params.Set("engine", "virtual_gamepad");
    common_params.Set("port", static_cast<int>(m_playerIndex));
    for (Common::ParamPackage & param : m_virtualButtonParams)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : m_virtualStickParams)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : m_virtualStickParams)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : m_virtualMotionParams)
    {
        param = common_params;
    }

    // TODO(german77): Replace this with an input profile or something better
    m_virtualButtonParams[(size_t)NativeButtonValues::A].Set("button", 0);
    m_virtualButtonParams[(size_t)NativeButtonValues::B].Set("button", 1);
    m_virtualButtonParams[(size_t)NativeButtonValues::X].Set("button", 2);
    m_virtualButtonParams[(size_t)NativeButtonValues::Y].Set("button", 3);
    m_virtualButtonParams[(size_t)NativeButtonValues::LStick].Set("button", 4);
    m_virtualButtonParams[(size_t)NativeButtonValues::RStick].Set("button", 5);
    m_virtualButtonParams[(size_t)NativeButtonValues::L].Set("button", 6);
    m_virtualButtonParams[(size_t)NativeButtonValues::R].Set("button", 7);
    m_virtualButtonParams[(size_t)NativeButtonValues::ZL].Set("button", 8);
    m_virtualButtonParams[(size_t)NativeButtonValues::ZR].Set("button", 9);
    m_virtualButtonParams[(size_t)NativeButtonValues::Plus].Set("button", 10);
    m_virtualButtonParams[(size_t)NativeButtonValues::Minus].Set("button", 11);
    m_virtualButtonParams[(size_t)NativeButtonValues::DLeft].Set("button", 12);
    m_virtualButtonParams[(size_t)NativeButtonValues::DUp].Set("button", 13);
    m_virtualButtonParams[(size_t)NativeButtonValues::DRight].Set("button", 14);
    m_virtualButtonParams[(size_t)NativeButtonValues::DDown].Set("button", 15);
    m_virtualButtonParams[(size_t)NativeButtonValues::SLLeft].Set("button", 16);
    m_virtualButtonParams[(size_t)NativeButtonValues::SRLeft].Set("button", 17);
    m_virtualButtonParams[(size_t)NativeButtonValues::Home].Set("button", 18);
    m_virtualButtonParams[(size_t)NativeButtonValues::Screenshot].Set("button", 19);
    m_virtualButtonParams[(size_t)NativeButtonValues::SLRight].Set("button", 20);
    m_virtualButtonParams[(size_t)NativeButtonValues::SRRight].Set("button", 21);

    m_virtualStickParams[(size_t)NativeAnalogValues::LStick].Set("axis_x", 0);
    m_virtualStickParams[(size_t)NativeAnalogValues::LStick].Set("axis_y", 1);
    m_virtualStickParams[(size_t)NativeAnalogValues::RStick].Set("axis_x", 2);
    m_virtualStickParams[(size_t)NativeAnalogValues::RStick].Set("axis_y", 3);
    m_virtualStickParams[(size_t)NativeAnalogValues::LStick].Set("deadzone", 0.0f);
    m_virtualStickParams[(size_t)NativeAnalogValues::LStick].Set("range", 1.0f);
    m_virtualStickParams[(size_t)NativeAnalogValues::RStick].Set("deadzone", 0.0f);
    m_virtualStickParams[(size_t)NativeAnalogValues::RStick].Set("range", 1.0f);

    m_virtualMotionParams[(size_t)NativeMotionValues::MotionLeft].Set("motion", 0);
    m_virtualMotionParams[(size_t)NativeMotionValues::MotionRight].Set("motion", 0);
}

void InputController::ReloadInput()
{
    // If you load any device here add the equivalent to the UnloadInput() function
    LoadDevices();
    for (std::size_t index = 0; index < m_buttonDevices.size(); ++index)
    {
        if (!m_buttonDevices[index])
        {
            continue;
        }
        const Common::UUID uuid{m_buttonParams[index].Get("guid", "")};
        m_buttonDevices[index]->SetCallback({
            .on_change = [this, index, uuid](const CallbackStatus & callback) {
                SetButton(callback, index, uuid);
            },
        });
        m_buttonDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_stickDevices.size(); ++index)
    {
        if (!m_stickDevices[index])
        {
            continue;
        }
        const Common::UUID uuid{m_stickParams[index].Get("guid", "")};
        m_stickDevices[index]->SetCallback({
            .on_change = [this, index, uuid](const CallbackStatus & callback) {
                SetStick(callback, index, uuid);
            },
        });
        m_stickDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_triggerDevices.size(); ++index)
    {
        if (!m_triggerDevices[index])
        {
            continue;
        }
        const Common::UUID uuid{m_triggerParams[index].Get("guid", "")};
        m_triggerDevices[index]->SetCallback({
            .on_change = [this, index, uuid](const CallbackStatus & callback) {
                SetTrigger(callback, index, uuid);
            },
        });
        m_triggerDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_batteryDevices.size(); ++index)
    {
        if (!m_batteryDevices[index])
        {
            continue;
        }
        m_batteryDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetBattery(callback, index);
            },
        });
        m_batteryDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_colorDevices.size(); ++index)
    {
        if (!m_colorDevices[index])
        {
            continue;
        }
        m_colorDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetColors(callback, index);
            },
        });
        m_colorDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_motionDevices.size(); ++index)
    {
        if (!m_motionDevices[index])
        {
            continue;
        }
        m_motionDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetMotion(callback, index);
            },
        });

        // Restore motion state
        std::scoped_lock lock{m_mutex};
        MotionInput & emulated_motion = m_controller.motion_values[index].emulated;
        emulated_motion.ResetRotations();
        emulated_motion.ResetQuaternion();
        UpdateMotionState(m_controller.motion_state.motion[index], emulated_motion, m_motionSensitivity);
    }

    for (std::size_t index = 0; index < m_cameraDevices.size(); ++index)
    {
        if (!m_cameraDevices[index])
        {
            continue;
        }
        m_cameraDevices[index]->SetCallback({
            .on_change = [this](const CallbackStatus & callback) { SetCamera(callback); },
        });
        m_cameraDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_ringAnalogDevices.size(); ++index)
    {
        if (!m_ringAnalogDevices[index])
        {
            continue;
        }
        m_ringAnalogDevices[index]->SetCallback({
            .on_change = [this](const CallbackStatus & callback) { SetRingAnalog(callback); },
        });
        m_ringAnalogDevices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < m_nfcDevices.size(); ++index)
    {
        if (!m_nfcDevices[index])
        {
            continue;
        }
        m_nfcDevices[index]->SetCallback({
            .on_change = [this](const CallbackStatus & callback) { SetNfc(callback); },
        });
        m_nfcDevices[index]->ForceUpdate();
    }

    // Register virtual devices. No need to force update
    for (std::size_t index = 0; index < m_virtualButtonDevices.size(); ++index)
    {
        if (!m_virtualButtonDevices[index])
        {
            continue;
        }
        m_virtualButtonDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetButton(callback, index, VIRTUAL_GAMEPAD_UUID);
            },
        });
    }

    for (std::size_t index = 0; index < m_virtualStickDevices.size(); ++index)
    {
        if (!m_virtualStickDevices[index])
        {
            continue;
        }
        m_virtualStickDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetStick(callback, index, VIRTUAL_GAMEPAD_UUID);
            },
        });
    }

    for (std::size_t index = 0; index < m_virtualMotionDevices.size(); ++index)
    {
        if (!m_virtualMotionDevices[index])
        {
            continue;
        }
        m_virtualMotionDevices[index]->SetCallback({
            .on_change = [this, index](const CallbackStatus & callback) {
                SetMotion(callback, index);
            },
        });
    }
    m_turboButtonState = 0;
    m_isInitialized = true;
}

void InputController::UnloadInput()
{
    m_isInitialized = false;
    for (InputDevicePtr & button : m_buttonDevices)
    {
        button.reset();
    }
    for (InputDevicePtr & stick : m_stickDevices)
    {
        stick.reset();
    }
    for (InputDevicePtr & motion : m_motionDevices)
    {
        motion.reset();
    }
    for (InputDevicePtr & trigger : m_triggerDevices)
    {
        trigger.reset();
    }
    for (InputDevicePtr & battery : m_batteryDevices)
    {
        battery.reset();
    }
    for (InputDevicePtr & color : m_colorDevices)
    {
        color.reset();
    }
    for (std::unique_ptr<OutputDevice> & output : m_outputDevices)
    {
        output.reset();
    }
    for (InputDevicePtr & button : m_virtualButtonDevices)
    {
        button.reset();
    }
    for (InputDevicePtr & stick : m_virtualStickDevices)
    {
        stick.reset();
    }
    for (InputDevicePtr & motion : m_virtualMotionDevices)
    {
        motion.reset();
    }
    for (InputDevicePtr & camera : m_cameraDevices)
    {
        camera.reset();
    }
    for (InputDevicePtr & ring : m_ringAnalogDevices)
    {
        ring.reset();
    }
    for (InputDevicePtr & nfc : m_nfcDevices)
    {
        nfc.reset();
    }
}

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

    switch ((NativeButtonValues)index)
    {
    case NativeButtonValues::A:
        m_controller.npad_button_state.a.Assign(current_status.value);
        m_controller.debug_pad_button_state.a.Assign(current_status.value);
        break;
    case NativeButtonValues::B:
        m_controller.npad_button_state.b.Assign(current_status.value);
        m_controller.debug_pad_button_state.b.Assign(current_status.value);
        break;
    case NativeButtonValues::X:
        m_controller.npad_button_state.x.Assign(current_status.value);
        m_controller.debug_pad_button_state.x.Assign(current_status.value);
        break;
    case NativeButtonValues::Y:
        m_controller.npad_button_state.y.Assign(current_status.value);
        m_controller.debug_pad_button_state.y.Assign(current_status.value);
        break;
    case NativeButtonValues::LStick:
        m_controller.npad_button_state.stick_l.Assign(current_status.value);
        break;
    case NativeButtonValues::RStick:
        m_controller.npad_button_state.stick_r.Assign(current_status.value);
        break;
    case NativeButtonValues::L:
        m_controller.npad_button_state.l.Assign(current_status.value);
        m_controller.debug_pad_button_state.l.Assign(current_status.value);
        break;
    case NativeButtonValues::R:
        m_controller.npad_button_state.r.Assign(current_status.value);
        m_controller.debug_pad_button_state.r.Assign(current_status.value);
        break;
    case NativeButtonValues::ZL:
        m_controller.npad_button_state.zl.Assign(current_status.value);
        m_controller.debug_pad_button_state.zl.Assign(current_status.value);
        break;
    case NativeButtonValues::ZR:
        m_controller.npad_button_state.zr.Assign(current_status.value);
        m_controller.debug_pad_button_state.zr.Assign(current_status.value);
        break;
    case NativeButtonValues::Plus:
        m_controller.npad_button_state.plus.Assign(current_status.value);
        m_controller.debug_pad_button_state.plus.Assign(current_status.value);
        break;
    case NativeButtonValues::Minus:
        m_controller.npad_button_state.minus.Assign(current_status.value);
        m_controller.debug_pad_button_state.minus.Assign(current_status.value);
        break;
    case NativeButtonValues::DLeft:
        m_controller.npad_button_state.left.Assign(current_status.value);
        m_controller.debug_pad_button_state.d_left.Assign(current_status.value);
        break;
    case NativeButtonValues::DUp:
        m_controller.npad_button_state.up.Assign(current_status.value);
        m_controller.debug_pad_button_state.d_up.Assign(current_status.value);
        break;
    case NativeButtonValues::DRight:
        m_controller.npad_button_state.right.Assign(current_status.value);
        m_controller.debug_pad_button_state.d_right.Assign(current_status.value);
        break;
    case NativeButtonValues::DDown:
        m_controller.npad_button_state.down.Assign(current_status.value);
        m_controller.debug_pad_button_state.d_down.Assign(current_status.value);
        break;
    case NativeButtonValues::SLLeft:
        m_controller.npad_button_state.left_sl.Assign(current_status.value);
        break;
    case NativeButtonValues::SLRight:
        m_controller.npad_button_state.right_sl.Assign(current_status.value);
        break;
    case NativeButtonValues::SRLeft:
        m_controller.npad_button_state.left_sr.Assign(current_status.value);
        break;
    case NativeButtonValues::SRRight:
        m_controller.npad_button_state.right_sr.Assign(current_status.value);
        break;
    case NativeButtonValues::Home:
        m_controller.home = current_status.value;
        break;
    case NativeButtonValues::Screenshot:
        m_controller.capture = current_status.value;
        break;
    case NativeButtonValues::NumButtons:
        break;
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

    UpdateMotionState(m_controller.motion_state.motion[index], emulated, m_motionSensitivity);
}

std::vector<Common::ParamPackage> InputController::MappedDevices() const
{
    std::vector<Common::ParamPackage> devices;
    auto add_device = [&devices](const Common::ParamPackage & param) {
        const std::vector<Common::ParamPackage>::iterator devices_it = std::find_if(devices.begin(), devices.end(), [&param](const Common::ParamPackage & param_) {
            return param.Get("engine", "") == param_.Get("engine", "") &&
                   param.Get("guid", "") == param_.Get("guid", "") &&
                   param.Get("port", 0) == param_.Get("port", 0) &&
                   param.Get("pad", 0) == param_.Get("pad", 0);
        });
        if (devices_it != devices.end())
        {
            return;
        }

        Common::ParamPackage & device = devices.emplace_back();
        device.Set("engine", param.Get("engine", ""));
        device.Set("guid", param.Get("guid", ""));
        device.Set("port", param.Get("port", 0));
        device.Set("pad", param.Get("pad", 0));
    };

    for (const Common::ParamPackage & param : m_buttonParams)
    {
        if (param.Has("engine"))
        {
            add_device(param);
        }
    }
    for (const Common::ParamPackage & param : m_stickParams)
    {
        if (param.Has("engine") && param.Get("engine", "") != "analog_from_button")
        {
            add_device(param);
        }
    }
    return devices;
}

IParamPackageList * InputController::GetMappedDevices() const
{
    return new IParamPackageListImpl(MappedDevices());
}

IParamPackage * InputController::GetButtonParam(uint32_t index) const
{
    return new IParamPackageImpl(index < m_buttonParams.size() ? m_buttonParams[index] : Common::ParamPackage{});
}

IParamPackage * InputController::GetStickParam(uint32_t index) const
{
    return new IParamPackageImpl(index < m_stickParams.size() ? m_stickParams[index] : Common::ParamPackage{});
}

IParamPackage * InputController::GetMotionParam(uint32_t index) const
{
    return new IParamPackageImpl(index < m_motionParams.size() ? m_motionParams[index] : Common::ParamPackage{});
}

void InputController::SetButtonParam(uint32_t index, const IParamPackage & param)
{
    if (index >= m_buttonParams.size())
    {
        return;
    }
    m_buttonParams[index] = Common::ParamPackage(param);
    ReloadInput();
}

void InputController::SetStickParam(uint32_t index, const IParamPackage & param)
{
    if (index >= m_stickParams.size())
    {
        return;
    }
    m_stickParams[index] = Common::ParamPackage(param);
    ReloadInput();
}

void InputController::SetMotionParam(uint32_t index, const IParamPackage & param)
{
    if (index >= m_motionParams.size())
    {
        return;
    }
    m_motionParams[index] = Common::ParamPackage(param);
    ReloadInput();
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
    state.debug_pad_buttons = m_controller.debug_pad_button_state.raw;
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

bool InputController::SetVibration(InputDeviceIndex device, const InputVibration & vibration_value)
{
    const std::size_t index = static_cast<std::size_t>(device);
    if (!m_isInitialized || index > static_cast<std::size_t>(InputDeviceIndex::Dual) || !m_outputDevices[index])
    {
        return false;
    }
    const SwitchHid_VibrationValue vibration{
        .low_amplitude = vibration_value.low_amplitude,
        .low_frequency = vibration_value.low_frequency,
        .high_amplitude = vibration_value.high_amplitude,
        .high_frequency = vibration_value.high_frequency,
    };

    // Skip duplicated vibrations
    if (index < m_lastVibrationValue.size())
    {
        if (m_lastVibrationValue[index] == vibration)
        {
            return inputSettings.vibration_enabled;
        }
        m_lastVibrationValue[index] = vibration;
    }

    if (!inputSettings.vibration_enabled)
    {
        return false;
    }

    const InputPlayer & player = inputSettings.players[m_playerIndex];
    const f32 strength = static_cast<f32>(player.vibration_strength) / 100.0f;

    if (!player.vibration_enabled)
    {
        return false;
    }

    if (!inputSettings.enable_accurate_vibrations && index < m_lastVibrationTimepoint.size())
    {
        using std::chrono::duration_cast;
        using std::chrono::milliseconds;
        using std::chrono::steady_clock;

        const steady_clock::time_point now = steady_clock::now();

        // Filter out non-zero vibrations that are within 15ms of each other.
        if ((vibration.low_amplitude != 0.0f || vibration.high_amplitude != 0.0f) && duration_cast<milliseconds>(now - m_lastVibrationTimepoint[index]) < milliseconds(15))
        {
            return false;
        }

        m_lastVibrationTimepoint[index] = now;
    }

    // Exponential amplification is too strong at low amplitudes. Switch to a linear
    // amplification if strength is set below 0.7f
    const VibrationAmplificationType type = strength > 0.7f ? VibrationAmplificationType::Exponential : VibrationAmplificationType::Linear;
    const VibrationStatus status = {
        .low_amplitude = std::min(vibration.low_amplitude * strength, 1.0f),
        .low_frequency = vibration.low_frequency,
        .high_amplitude = std::min(vibration.high_amplitude * strength, 1.0f),
        .high_frequency = vibration.high_frequency,
        .type = type,
    };

    // Send vibrations to Android's input overlay
    m_outputDevices[OUTPUT_DEVICE_ANDROID]->SetVibration(status);

    return m_outputDevices[index]->SetVibration(status) == InputDriverResult::Success;
}

bool InputController::IsVibrationEnabled(InputDeviceIndex device) const
{
    const std::size_t index = static_cast<std::size_t>(device);
    if (!m_isInitialized || !inputSettings.players[m_playerIndex].vibration_enabled)
    {
        return false;
    }
    if (index >= m_outputDevices.size() || !m_outputDevices[index])
    {
        return false;
    }
    return m_outputDevices[index]->IsVibrationEnabled();
}

InputDriverResult InputController::SetPollingMode(InputDeviceIndex device, InputPollingMode polling_mode)
{
    LOG_INFO(Input, "Set polling mode {}, device_index={}", polling_mode, static_cast<uint32_t>(device));

    if (!m_isInitialized)
    {
        return InputDriverResult::InvalidHandle;
    }

    std::unique_ptr<OutputDevice> & left_output_device = m_outputDevices[OUTPUT_DEVICE_LEFT];
    std::unique_ptr<OutputDevice> & right_output_device = m_outputDevices[OUTPUT_DEVICE_RIGHT];
    std::unique_ptr<OutputDevice> & nfc_output_device = m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC];

    if (device == InputDeviceIndex::Left)
    {
        m_controller.left_polling_mode = polling_mode;
        return left_output_device->SetPollingMode(polling_mode);
    }

    if (device == InputDeviceIndex::Right)
    {
        m_controller.right_polling_mode = polling_mode;
        const InputDriverResult virtual_nfc_result = nfc_output_device->SetPollingMode(polling_mode);
        const InputDriverResult mapped_nfc_result = right_output_device->SetPollingMode(polling_mode);

        // Restore previous state
        if (mapped_nfc_result != InputDriverResult::Success)
        {
            right_output_device->SetPollingMode(InputPollingMode::Active);
        }

        if (virtual_nfc_result == InputDriverResult::Success)
        {
            return virtual_nfc_result;
        }
        return mapped_nfc_result;
    }

    m_controller.left_polling_mode = polling_mode;
    m_controller.right_polling_mode = polling_mode;
    left_output_device->SetPollingMode(polling_mode);
    right_output_device->SetPollingMode(polling_mode);
    nfc_output_device->SetPollingMode(polling_mode);
    return InputDriverResult::Success;
}

bool InputController::SetCameraFormat(InputCameraFormat format)
{
    LOG_INFO(Input, "Set camera format {}", static_cast<uint32_t>(format));

    if (!m_isInitialized)
    {
        return false;
    }

    // Only the right Joy-Con has an IR camera
    return m_outputDevices[OUTPUT_DEVICE_RIGHT]->SetCameraFormat(format) == InputDriverResult::Success;
}

void InputController::SetLedPattern(bool led1, bool led2, bool led3, bool led4)
{
    if (!m_isInitialized)
    {
        return;
    }

    const LedStatus status = {
        .led_1 = led1,
        .led_2 = led2,
        .led_3 = led3,
        .led_4 = led4,
    };
    for (std::unique_ptr<OutputDevice> & device : m_outputDevices)
    {
        if (device)
        {
            device->SetLED(status);
        }
    }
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

InputNfcState InputController::SupportsNfc() const
{
    if (!m_isInitialized)
    {
        return InputNfcState::NotSupported;
    }
    return m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->SupportsNfc();
}

bool InputController::StartNfcPolling()
{
    if (!m_isInitialized)
    {
        return false;
    }

    const InputNfcState device_result = m_outputDevices[OUTPUT_DEVICE_RIGHT]->StartNfcPolling();
    const InputNfcState virtual_device_result = m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->StartNfcPolling();

    return device_result == InputNfcState::Success || virtual_device_result == InputNfcState::Success;
}

bool InputController::StopNfcPolling()
{
    if (!m_isInitialized)
    {
        return false;
    }

    const InputNfcState device_result = m_outputDevices[OUTPUT_DEVICE_RIGHT]->StopNfcPolling();
    const InputNfcState virtual_device_result = m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->StopNfcPolling();

    return device_result == InputNfcState::Success || virtual_device_result == InputNfcState::Success;
}

bool InputController::ReadAmiiboData(uint8_t * data, uint32_t dataSize, uint32_t & readSize)
{
    readSize = 0;
    if (!m_isInitialized)
    {
        return false;
    }

    std::vector<u8> amiibo;
    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->ReadAmiiboData(amiibo) != InputNfcState::Success &&
        m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->ReadAmiiboData(amiibo) != InputNfcState::Success)
    {
        return false;
    }

    // Report the full size so the caller can retry with a larger buffer
    readSize = static_cast<uint32_t>(amiibo.size());
    if (data == nullptr || amiibo.size() > dataSize)
    {
        return false;
    }
    std::memcpy(data, amiibo.data(), amiibo.size());
    return true;
}

bool InputController::WriteNfcData(const uint8_t * data, uint32_t dataSize)
{
    if (!m_isInitialized || data == nullptr)
    {
        return false;
    }

    const std::vector<u8> nfc_data(data, data + dataSize);
    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->SupportsNfc() != InputNfcState::NotSupported)
    {
        return m_outputDevices[OUTPUT_DEVICE_RIGHT]->WriteNfcData(nfc_data) == InputNfcState::Success;
    }
    return m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->WriteNfcData(nfc_data) == InputNfcState::Success;
}

bool InputController::ReadMifareData(const InputMifareRequest & request, InputMifareRequest & outData)
{
    if (!m_isInitialized)
    {
        return false;
    }

    InputMifareRequest out_request{};
    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->ReadMifareData(request, out_request) != InputNfcState::Success &&
        m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->ReadMifareData(request, out_request) != InputNfcState::Success)
    {
        return false;
    }
    outData = out_request;
    return true;
}

bool InputController::WriteMifareData(const InputMifareRequest & request)
{
    if (!m_isInitialized)
    {
        return false;
    }

    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->WriteMifareData(request) == InputNfcState::Success)
    {
        return true;
    }
    return m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->WriteMifareData(request) == InputNfcState::Success;
}

void InputController::RegisterCallback(ControllerEventCallback callback, void * userData)
{
    std::scoped_lock lock{m_callbackMutex};
    m_callbackList.emplace_back(callback, userData);
}

void InputController::UnregisterCallback(ControllerEventCallback callback, void * userData)
{
    std::scoped_lock lock{m_callbackMutex};
    for (std::vector<std::pair<ControllerEventCallback, void *>>::iterator it = m_callbackList.begin(); it != m_callbackList.end(); ++it)
    {
        if (it->first == callback && it->second == userData)
        {
            m_callbackList.erase(it);
            return;
        }
    }
}

void InputController::TriggerOnChange(ControllerTriggerType type)
{
    std::scoped_lock lock{m_callbackMutex};
    for (const std::pair<ControllerEventCallback, void *> & callback : m_callbackList)
    {
        callback.first(type, callback.second);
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

    SwitchHid_NpadButtonState button_mask{};
    for (std::size_t index = 0; index < m_controller.button_values.size(); ++index)
    {
        if (!m_controller.button_values[index].turbo)
        {
            continue;
        }

        switch ((NativeButtonValues)index)
        {
        case NativeButtonValues::A:
            button_mask.a.Assign(1);
            break;
        case NativeButtonValues::B:
            button_mask.b.Assign(1);
            break;
        case NativeButtonValues::X:
            button_mask.x.Assign(1);
            break;
        case NativeButtonValues::Y:
            button_mask.y.Assign(1);
            break;
        case NativeButtonValues::L:
            button_mask.l.Assign(1);
            break;
        case NativeButtonValues::R:
            button_mask.r.Assign(1);
            break;
        case NativeButtonValues::ZL:
            button_mask.zl.Assign(1);
            break;
        case NativeButtonValues::ZR:
            button_mask.zr.Assign(1);
            break;
        case NativeButtonValues::DLeft:
            button_mask.left.Assign(1);
            break;
        case NativeButtonValues::DUp:
            button_mask.up.Assign(1);
            break;
        case NativeButtonValues::DRight:
            button_mask.right.Assign(1);
            break;
        case NativeButtonValues::DDown:
            button_mask.down.Assign(1);
            break;
        case NativeButtonValues::SLLeft:
            button_mask.left_sl.Assign(1);
            break;
        case NativeButtonValues::SLRight:
            button_mask.right_sl.Assign(1);
            break;
        case NativeButtonValues::SRLeft:
            button_mask.left_sr.Assign(1);
            break;
        case NativeButtonValues::SRRight:
            button_mask.right_sr.Assign(1);
            break;
        default:
            break;
        }
    }

    return static_cast<SwitchHid_NpadButton>(~button_mask.raw);
}
