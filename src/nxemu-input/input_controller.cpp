// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <yuzu_common/scope_exit.h>

#include "input_controller.h"
#include "input_converter.h"
#include "input_settings.h"
#include "yuzu_common/polyfill_ranges.h"

namespace InputModule
{
namespace
{
constexpr s32 HID_JOYSTICK_MAX = 0x7fff;
constexpr s32 HID_TRIGGER_MAX = 0x7fff;
constexpr u32 TURBO_BUTTON_DELAY = 4;
// Use a common UUID for TAS and Virtual Gamepad
constexpr Common::UUID TAS_UUID = Common::UUID{{0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x7, 0xA5, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0}};
constexpr Common::UUID VIRTUAL_UUID = Common::UUID{{0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x7, 0xFF, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0}};

// Output device slots
constexpr std::size_t OutputLeft = 0;
constexpr std::size_t OutputRight = 1;
constexpr std::size_t OutputCamera = 2;
constexpr std::size_t OutputVirtualNfc = 3;
constexpr std::size_t OutputAndroid = 4;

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

InputDriverResult ToInputResult(Common::Input::DriverResult result)
{
    return static_cast<InputDriverResult>(result);
}

InputNfcState ToInputNfcState(Common::Input::NfcState state)
{
    return static_cast<InputNfcState>(state);
}

Common::Input::MifareRequest ToMifareRequest(const InputMifareRequest & request)
{
    static_assert(sizeof(Common::Input::MifareRequest) == sizeof(InputMifareRequest));
    Common::Input::MifareRequest result{};
    std::memcpy(&result, &request, sizeof(result));
    return result;
}
} // namespace

InputController::InputController(uint32_t player_index_) :
    player_index(player_index_),
    has_virtual_devices(player_index_ == 0 || player_index_ == INPUT_PLAYER_HANDHELD)
{
}

InputController::~InputController() = default;

void InputController::GetPlayerConfig(InputPlayerConfig & config) const
{
    const InputPlayer & player = inputSettings.players[player_index];
    config.connected = player.connected;
    config.controller_type = player.controller_type;
    config.body_color_left = player.body_color_left;
    config.body_color_right = player.body_color_right;
    config.button_color_left = player.button_color_left;
    config.button_color_right = player.button_color_right;
}

void InputController::SetPlayerConfig(const InputPlayerConfig & config)
{
    InputPlayer & player = inputSettings.players[player_index];
    player.connected = config.connected;
    player.controller_type = config.controller_type;
    player.body_color_left = config.body_color_left;
    player.body_color_right = config.body_color_right;
    player.button_color_left = config.button_color_left;
    player.button_color_right = config.button_color_right;
}

void InputController::ReloadFromSettings()
{
    const InputPlayer & player = inputSettings.players[player_index];

    for (std::size_t index = 0; index < player.buttons.size(); ++index)
    {
        button_params[index] = Common::ParamPackage(player.buttons[index]);
    }
    for (std::size_t index = 0; index < player.analogs.size(); ++index)
    {
        stick_params[index] = Common::ParamPackage(player.analogs[index]);
    }
    for (std::size_t index = 0; index < player.motions.size(); ++index)
    {
        motion_params[index] = Common::ParamPackage(player.motions[index]);
    }

    {
        std::scoped_lock lock{mutex};
        controller.color_values = {};
    }

    ring_params[0] = Common::ParamPackage(inputSettings.ringcon_analogs);

    // Disable special features before reloading the devices
    if (controller.right_polling_mode != Common::Input::PollingMode::Active)
    {
        SetPollingMode(InputDeviceIndex::Right, InputPollingMode::Active);
    }

    ReloadInput();
}

void InputController::SaveCurrentConfig()
{
    InputPlayer & player = inputSettings.players[player_index];
    for (std::size_t index = 0; index < player.buttons.size(); ++index)
    {
        player.buttons[index] = button_params[index].Serialize();
    }
    for (std::size_t index = 0; index < player.analogs.size(); ++index)
    {
        player.analogs[index] = stick_params[index].Serialize();
    }
    for (std::size_t index = 0; index < player.motions.size(); ++index)
    {
        player.motions[index] = motion_params[index].Serialize();
    }
    if (player_index == 0)
    {
        inputSettings.ringcon_analogs = ring_params[0].Serialize();
    }
}

void InputController::LoadDevices()
{
    // TODO(german77): Use more buttons to detect the correct device
    const Common::ParamPackage & left_joycon = button_params[(size_t)NativeButtonValues::DRight];
    const Common::ParamPackage & right_joycon = button_params[(size_t)NativeButtonValues::A];

    // Triggers for GC controllers
    trigger_params[(size_t)PadTrigger::LTrigger] = button_params[(size_t)NativeButtonValues::ZL];
    trigger_params[(size_t)PadTrigger::RTrigger] = button_params[(size_t)NativeButtonValues::ZR];

    color_params[0] = left_joycon;
    color_params[1] = right_joycon;
    color_params[0].Set("color", true);
    color_params[1].Set("color", true);

    battery_params[0] = left_joycon;
    battery_params[1] = right_joycon;
    battery_params[0].Set("battery", true);
    battery_params[1].Set("battery", true);

    camera_params[0] = right_joycon;
    camera_params[0].Set("camera", true);
    nfc_params[1] = right_joycon;
    nfc_params[1].Set("nfc", true);

    // Only map virtual devices to the first controller
    if (has_virtual_devices)
    {
        camera_params[1] = Common::ParamPackage{"engine:camera,camera:1"};
        nfc_params[0] = Common::ParamPackage{"engine:virtual_amiibo,nfc:1"};
#ifndef ANDROID
        ring_params[1] = Common::ParamPackage{"engine:joycon,axis_x:100,axis_y:101"};
#else
        android_params = Common::ParamPackage{"engine:android,port:100"};
#endif
    }

    output_params[0] = left_joycon;
    output_params[1] = right_joycon;
    output_params[2] = camera_params[1];
    output_params[3] = nfc_params[0];
    output_params[4] = android_params;
    output_params[0].Set("output", true);
    output_params[1].Set("output", true);
    output_params[2].Set("output", true);
    output_params[3].Set("output", true);
    output_params[4].Set("output", true);

    LoadTASParams();
    LoadVirtualGamepadParams();

    std::ranges::transform(button_params, button_devices.begin(), Common::Input::CreateInputDevice);
    std::ranges::transform(stick_params, stick_devices.begin(), Common::Input::CreateInputDevice);
    std::ranges::transform(motion_params, motion_devices.begin(), Common::Input::CreateInputDevice);
    std::ranges::transform(trigger_params, trigger_devices.begin(),
                           Common::Input::CreateInputDevice);
    std::ranges::transform(battery_params, battery_devices.begin(),
                           Common::Input::CreateInputDevice);
    std::ranges::transform(color_params, color_devices.begin(), Common::Input::CreateInputDevice);
    std::ranges::transform(camera_params, camera_devices.begin(), Common::Input::CreateInputDevice);
    std::ranges::transform(ring_params, ring_analog_devices.begin(),
                           Common::Input::CreateInputDevice);
    std::ranges::transform(nfc_params, nfc_devices.begin(), Common::Input::CreateInputDevice);
    std::ranges::transform(output_params, output_devices.begin(),
                           Common::Input::CreateOutputDevice);

    // Initialize TAS devices
    std::ranges::transform(tas_button_params, tas_button_devices.begin(),
                           Common::Input::CreateInputDevice);
    std::ranges::transform(tas_stick_params, tas_stick_devices.begin(),
                           Common::Input::CreateInputDevice);

    // Initialize virtual gamepad devices
    std::ranges::transform(virtual_button_params, virtual_button_devices.begin(),
                           Common::Input::CreateInputDevice);
    std::ranges::transform(virtual_stick_params, virtual_stick_devices.begin(),
                           Common::Input::CreateInputDevice);
    std::ranges::transform(virtual_motion_params, virtual_motion_devices.begin(),
                           Common::Input::CreateInputDevice);
}

void InputController::LoadTASParams()
{
    Common::ParamPackage common_params{};
    common_params.Set("engine", "tas");
    common_params.Set("port", static_cast<int>(player_index));
    for (Common::ParamPackage & param : tas_button_params)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : tas_stick_params)
    {
        param = common_params;
    }

    // TODO(german77): Replace this with an input profile or something better
    tas_button_params[(size_t)NativeButtonValues::A].Set("button", 0);
    tas_button_params[(size_t)NativeButtonValues::B].Set("button", 1);
    tas_button_params[(size_t)NativeButtonValues::X].Set("button", 2);
    tas_button_params[(size_t)NativeButtonValues::Y].Set("button", 3);
    tas_button_params[(size_t)NativeButtonValues::LStick].Set("button", 4);
    tas_button_params[(size_t)NativeButtonValues::RStick].Set("button", 5);
    tas_button_params[(size_t)NativeButtonValues::L].Set("button", 6);
    tas_button_params[(size_t)NativeButtonValues::R].Set("button", 7);
    tas_button_params[(size_t)NativeButtonValues::ZL].Set("button", 8);
    tas_button_params[(size_t)NativeButtonValues::ZR].Set("button", 9);
    tas_button_params[(size_t)NativeButtonValues::Plus].Set("button", 10);
    tas_button_params[(size_t)NativeButtonValues::Minus].Set("button", 11);
    tas_button_params[(size_t)NativeButtonValues::DLeft].Set("button", 12);
    tas_button_params[(size_t)NativeButtonValues::DUp].Set("button", 13);
    tas_button_params[(size_t)NativeButtonValues::DRight].Set("button", 14);
    tas_button_params[(size_t)NativeButtonValues::DDown].Set("button", 15);
    tas_button_params[(size_t)NativeButtonValues::SLLeft].Set("button", 16);
    tas_button_params[(size_t)NativeButtonValues::SRLeft].Set("button", 17);
    tas_button_params[(size_t)NativeButtonValues::Home].Set("button", 18);
    tas_button_params[(size_t)NativeButtonValues::Screenshot].Set("button", 19);
    tas_button_params[(size_t)NativeButtonValues::SLRight].Set("button", 20);
    tas_button_params[(size_t)NativeButtonValues::SRRight].Set("button", 21);

    tas_stick_params[(size_t)NativeAnalogValues::LStick].Set("axis_x", 0);
    tas_stick_params[(size_t)NativeAnalogValues::LStick].Set("axis_y", 1);
    tas_stick_params[(size_t)NativeAnalogValues::RStick].Set("axis_x", 2);
    tas_stick_params[(size_t)NativeAnalogValues::RStick].Set("axis_y", 3);

    // set to optimal stick to avoid sanitizing the stick and tweaking the coordinates
    // making sure they play back in the game as originally written down in the script file
    tas_stick_params[(size_t)NativeAnalogValues::LStick].Set("deadzone", 0.0f);
    tas_stick_params[(size_t)NativeAnalogValues::LStick].Set("range", 1.0f);
    tas_stick_params[(size_t)NativeAnalogValues::RStick].Set("deadzone", 0.0f);
    tas_stick_params[(size_t)NativeAnalogValues::RStick].Set("range", 1.0f);
}

void InputController::LoadVirtualGamepadParams()
{
    Common::ParamPackage common_params{};
    common_params.Set("engine", "virtual_gamepad");
    common_params.Set("port", static_cast<int>(player_index));
    for (Common::ParamPackage & param : virtual_button_params)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : virtual_stick_params)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : virtual_stick_params)
    {
        param = common_params;
    }
    for (Common::ParamPackage & param : virtual_motion_params)
    {
        param = common_params;
    }

    // TODO(german77): Replace this with an input profile or something better
    virtual_button_params[(size_t)NativeButtonValues::A].Set("button", 0);
    virtual_button_params[(size_t)NativeButtonValues::B].Set("button", 1);
    virtual_button_params[(size_t)NativeButtonValues::X].Set("button", 2);
    virtual_button_params[(size_t)NativeButtonValues::Y].Set("button", 3);
    virtual_button_params[(size_t)NativeButtonValues::LStick].Set("button", 4);
    virtual_button_params[(size_t)NativeButtonValues::RStick].Set("button", 5);
    virtual_button_params[(size_t)NativeButtonValues::L].Set("button", 6);
    virtual_button_params[(size_t)NativeButtonValues::R].Set("button", 7);
    virtual_button_params[(size_t)NativeButtonValues::ZL].Set("button", 8);
    virtual_button_params[(size_t)NativeButtonValues::ZR].Set("button", 9);
    virtual_button_params[(size_t)NativeButtonValues::Plus].Set("button", 10);
    virtual_button_params[(size_t)NativeButtonValues::Minus].Set("button", 11);
    virtual_button_params[(size_t)NativeButtonValues::DLeft].Set("button", 12);
    virtual_button_params[(size_t)NativeButtonValues::DUp].Set("button", 13);
    virtual_button_params[(size_t)NativeButtonValues::DRight].Set("button", 14);
    virtual_button_params[(size_t)NativeButtonValues::DDown].Set("button", 15);
    virtual_button_params[(size_t)NativeButtonValues::SLLeft].Set("button", 16);
    virtual_button_params[(size_t)NativeButtonValues::SRLeft].Set("button", 17);
    virtual_button_params[(size_t)NativeButtonValues::Home].Set("button", 18);
    virtual_button_params[(size_t)NativeButtonValues::Screenshot].Set("button", 19);
    virtual_button_params[(size_t)NativeButtonValues::SLRight].Set("button", 20);
    virtual_button_params[(size_t)NativeButtonValues::SRRight].Set("button", 21);

    virtual_stick_params[(size_t)NativeAnalogValues::LStick].Set("axis_x", 0);
    virtual_stick_params[(size_t)NativeAnalogValues::LStick].Set("axis_y", 1);
    virtual_stick_params[(size_t)NativeAnalogValues::RStick].Set("axis_x", 2);
    virtual_stick_params[(size_t)NativeAnalogValues::RStick].Set("axis_y", 3);
    virtual_stick_params[(size_t)NativeAnalogValues::LStick].Set("deadzone", 0.0f);
    virtual_stick_params[(size_t)NativeAnalogValues::LStick].Set("range", 1.0f);
    virtual_stick_params[(size_t)NativeAnalogValues::RStick].Set("deadzone", 0.0f);
    virtual_stick_params[(size_t)NativeAnalogValues::RStick].Set("range", 1.0f);

    virtual_motion_params[(size_t)NativeMotionValues::MotionLeft].Set("motion", 0);
    virtual_motion_params[(size_t)NativeMotionValues::MotionRight].Set("motion", 0);
}

void InputController::ReloadInput()
{
    // If you load any device here add the equivalent to the UnloadInput() function
    LoadDevices();
    for (std::size_t index = 0; index < button_devices.size(); ++index)
    {
        if (!button_devices[index])
        {
            continue;
        }
        const Common::UUID uuid{button_params[index].Get("guid", "")};
        button_devices[index]->SetCallback({
            .on_change =
                [this, index, uuid](const Common::Input::CallbackStatus & callback) {
                    SetButton(callback, index, uuid);
                },
        });
        button_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < stick_devices.size(); ++index)
    {
        if (!stick_devices[index])
        {
            continue;
        }
        const Common::UUID uuid{stick_params[index].Get("guid", "")};
        stick_devices[index]->SetCallback({
            .on_change =
                [this, index, uuid](const Common::Input::CallbackStatus & callback) {
                    SetStick(callback, index, uuid);
                },
        });
        stick_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < trigger_devices.size(); ++index)
    {
        if (!trigger_devices[index])
        {
            continue;
        }
        const Common::UUID uuid{trigger_params[index].Get("guid", "")};
        trigger_devices[index]->SetCallback({
            .on_change =
                [this, index, uuid](const Common::Input::CallbackStatus & callback) {
                    SetTrigger(callback, index, uuid);
                },
        });
        trigger_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < battery_devices.size(); ++index)
    {
        if (!battery_devices[index])
        {
            continue;
        }
        battery_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetBattery(callback, index);
                },
        });
        battery_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < color_devices.size(); ++index)
    {
        if (!color_devices[index])
        {
            continue;
        }
        color_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetColors(callback, index);
                },
        });
        color_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < motion_devices.size(); ++index)
    {
        if (!motion_devices[index])
        {
            continue;
        }
        motion_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetMotion(callback, index);
                },
        });

        // Restore motion state
        std::scoped_lock lock{mutex};
        MotionInput & emulated_motion = controller.motion_values[index].emulated;
        emulated_motion.ResetRotations();
        emulated_motion.ResetQuaternion();
        UpdateMotionState(controller.motion_state.motion[index], emulated_motion, motion_sensitivity);
    }

    for (std::size_t index = 0; index < camera_devices.size(); ++index)
    {
        if (!camera_devices[index])
        {
            continue;
        }
        camera_devices[index]->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus & callback) { SetCamera(callback); },
        });
        camera_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < ring_analog_devices.size(); ++index)
    {
        if (!ring_analog_devices[index])
        {
            continue;
        }
        ring_analog_devices[index]->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus & callback) { SetRingAnalog(callback); },
        });
        ring_analog_devices[index]->ForceUpdate();
    }

    for (std::size_t index = 0; index < nfc_devices.size(); ++index)
    {
        if (!nfc_devices[index])
        {
            continue;
        }
        nfc_devices[index]->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus & callback) { SetNfc(callback); },
        });
        nfc_devices[index]->ForceUpdate();
    }

    // Register TAS devices. No need to force update
    for (std::size_t index = 0; index < tas_button_devices.size(); ++index)
    {
        if (!tas_button_devices[index])
        {
            continue;
        }
        tas_button_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetButton(callback, index, TAS_UUID);
                },
        });
    }

    for (std::size_t index = 0; index < tas_stick_devices.size(); ++index)
    {
        if (!tas_stick_devices[index])
        {
            continue;
        }
        tas_stick_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetStick(callback, index, TAS_UUID);
                },
        });
    }

    // Register virtual devices. No need to force update
    for (std::size_t index = 0; index < virtual_button_devices.size(); ++index)
    {
        if (!virtual_button_devices[index])
        {
            continue;
        }
        virtual_button_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetButton(callback, index, VIRTUAL_UUID);
                },
        });
    }

    for (std::size_t index = 0; index < virtual_stick_devices.size(); ++index)
    {
        if (!virtual_stick_devices[index])
        {
            continue;
        }
        virtual_stick_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetStick(callback, index, VIRTUAL_UUID);
                },
        });
    }

    for (std::size_t index = 0; index < virtual_motion_devices.size(); ++index)
    {
        if (!virtual_motion_devices[index])
        {
            continue;
        }
        virtual_motion_devices[index]->SetCallback({
            .on_change =
                [this, index](const Common::Input::CallbackStatus & callback) {
                    SetMotion(callback, index);
                },
        });
    }
    turbo_button_state = 0;
    is_initialized = true;
}

void InputController::UnloadInput()
{
    is_initialized = false;
    for (InputDevicePtr & button : button_devices)
    {
        button.reset();
    }
    for (InputDevicePtr & stick : stick_devices)
    {
        stick.reset();
    }
    for (InputDevicePtr & motion : motion_devices)
    {
        motion.reset();
    }
    for (InputDevicePtr & trigger : trigger_devices)
    {
        trigger.reset();
    }
    for (InputDevicePtr & battery : battery_devices)
    {
        battery.reset();
    }
    for (InputDevicePtr & color : color_devices)
    {
        color.reset();
    }
    for (std::unique_ptr<Common::Input::OutputDevice> & output : output_devices)
    {
        output.reset();
    }
    for (InputDevicePtr & button : tas_button_devices)
    {
        button.reset();
    }
    for (InputDevicePtr & stick : tas_stick_devices)
    {
        stick.reset();
    }
    for (InputDevicePtr & button : virtual_button_devices)
    {
        button.reset();
    }
    for (InputDevicePtr & stick : virtual_stick_devices)
    {
        stick.reset();
    }
    for (InputDevicePtr & motion : virtual_motion_devices)
    {
        motion.reset();
    }
    for (InputDevicePtr & camera : camera_devices)
    {
        camera.reset();
    }
    for (InputDevicePtr & ring : ring_analog_devices)
    {
        ring.reset();
    }
    for (InputDevicePtr & nfc : nfc_devices)
    {
        nfc.reset();
    }
}

void InputController::SetButton(const Common::Input::CallbackStatus & callback, std::size_t index, Common::UUID uuid)
{
    if (index >= controller.button_values.size())
    {
        return;
    }
    std::unique_lock lock{mutex};
    bool value_changed = false;
    const Common::Input::ButtonStatus new_status = TransformToButton(callback);
    Common::Input::ButtonStatus & current_status = controller.button_values[index];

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
        controller.npad_button_state.a.Assign(current_status.value);
        controller.debug_pad_button_state.a.Assign(current_status.value);
        break;
    case NativeButtonValues::B:
        controller.npad_button_state.b.Assign(current_status.value);
        controller.debug_pad_button_state.b.Assign(current_status.value);
        break;
    case NativeButtonValues::X:
        controller.npad_button_state.x.Assign(current_status.value);
        controller.debug_pad_button_state.x.Assign(current_status.value);
        break;
    case NativeButtonValues::Y:
        controller.npad_button_state.y.Assign(current_status.value);
        controller.debug_pad_button_state.y.Assign(current_status.value);
        break;
    case NativeButtonValues::LStick:
        controller.npad_button_state.stick_l.Assign(current_status.value);
        break;
    case NativeButtonValues::RStick:
        controller.npad_button_state.stick_r.Assign(current_status.value);
        break;
    case NativeButtonValues::L:
        controller.npad_button_state.l.Assign(current_status.value);
        controller.debug_pad_button_state.l.Assign(current_status.value);
        break;
    case NativeButtonValues::R:
        controller.npad_button_state.r.Assign(current_status.value);
        controller.debug_pad_button_state.r.Assign(current_status.value);
        break;
    case NativeButtonValues::ZL:
        controller.npad_button_state.zl.Assign(current_status.value);
        controller.debug_pad_button_state.zl.Assign(current_status.value);
        break;
    case NativeButtonValues::ZR:
        controller.npad_button_state.zr.Assign(current_status.value);
        controller.debug_pad_button_state.zr.Assign(current_status.value);
        break;
    case NativeButtonValues::Plus:
        controller.npad_button_state.plus.Assign(current_status.value);
        controller.debug_pad_button_state.plus.Assign(current_status.value);
        break;
    case NativeButtonValues::Minus:
        controller.npad_button_state.minus.Assign(current_status.value);
        controller.debug_pad_button_state.minus.Assign(current_status.value);
        break;
    case NativeButtonValues::DLeft:
        controller.npad_button_state.left.Assign(current_status.value);
        controller.debug_pad_button_state.d_left.Assign(current_status.value);
        break;
    case NativeButtonValues::DUp:
        controller.npad_button_state.up.Assign(current_status.value);
        controller.debug_pad_button_state.d_up.Assign(current_status.value);
        break;
    case NativeButtonValues::DRight:
        controller.npad_button_state.right.Assign(current_status.value);
        controller.debug_pad_button_state.d_right.Assign(current_status.value);
        break;
    case NativeButtonValues::DDown:
        controller.npad_button_state.down.Assign(current_status.value);
        controller.debug_pad_button_state.d_down.Assign(current_status.value);
        break;
    case NativeButtonValues::SLLeft:
        controller.npad_button_state.left_sl.Assign(current_status.value);
        break;
    case NativeButtonValues::SLRight:
        controller.npad_button_state.right_sl.Assign(current_status.value);
        break;
    case NativeButtonValues::SRLeft:
        controller.npad_button_state.left_sr.Assign(current_status.value);
        break;
    case NativeButtonValues::SRRight:
        controller.npad_button_state.right_sr.Assign(current_status.value);
        break;
    case NativeButtonValues::Home:
        controller.home = current_status.value;
        break;
    case NativeButtonValues::Screenshot:
        controller.capture = current_status.value;
        break;
    case NativeButtonValues::NumButtons:
        break;
    }

    lock.unlock();
    TriggerOnChange(ControllerTriggerType::Button);
}

void InputController::SetStick(const Common::Input::CallbackStatus & callback, std::size_t index, Common::UUID uuid)
{
    if (index >= (sizeof(controller.stick_values.status) / sizeof(controller.stick_values.status[0])))
    {
        return;
    }
    auto trigger_guard = SCOPE_GUARD
    {
        TriggerOnChange(ControllerTriggerType::Stick);
    };
    std::scoped_lock lock{mutex};
    const StickStatus stick_value = TransformToStick(callback);

    // Only read stick values that have the same uuid or are over the threshold to avoid flapping
    if (memcmp(&controller.stick_values.status[index].uuid, uuid.uuid.data(), uuid.uuid.size()) != 0)
    {
        const bool is_tas = uuid == TAS_UUID;
        if (is_tas && stick_value.x.value == 0 && stick_value.y.value == 0)
        {
            trigger_guard.Cancel();
            return;
        }
        if (!is_tas && !stick_value.down && !stick_value.up && !stick_value.left &&
            !stick_value.right)
        {
            trigger_guard.Cancel();
            return;
        }
    }

    controller.stick_values.status[index] = stick_value;
    memcpy(controller.stick_values.status[index].uuid, uuid.uuid.data(), uuid.uuid.size());

    const InputStick stick{
        .x = static_cast<s32>(controller.stick_values.status[index].x.value * HID_JOYSTICK_MAX),
        .y = static_cast<s32>(controller.stick_values.status[index].y.value * HID_JOYSTICK_MAX),
    };

    switch ((NativeAnalogValues)index)
    {
    case NativeAnalogValues::LStick:
        controller.left_stick = stick;
        controller.npad_button_state.stick_l_left.Assign(controller.stick_values.status[index].left);
        controller.npad_button_state.stick_l_up.Assign(controller.stick_values.status[index].up);
        controller.npad_button_state.stick_l_right.Assign(controller.stick_values.status[index].right);
        controller.npad_button_state.stick_l_down.Assign(controller.stick_values.status[index].down);
        break;
    case NativeAnalogValues::RStick:
        controller.right_stick = stick;
        controller.npad_button_state.stick_r_left.Assign(controller.stick_values.status[index].left);
        controller.npad_button_state.stick_r_up.Assign(controller.stick_values.status[index].up);
        controller.npad_button_state.stick_r_right.Assign(controller.stick_values.status[index].right);
        controller.npad_button_state.stick_r_down.Assign(controller.stick_values.status[index].down);
        break;
    case NativeAnalogValues::NumAnalogs:
        break;
    }
}

void InputController::SetMotion(const Common::Input::CallbackStatus & callback, std::size_t index)
{
    if (index >= controller.motion_values.size())
    {
        return;
    }
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::Motion);
    };
    std::scoped_lock lock{mutex};
    Common::Input::MotionStatus & raw_status = controller.motion_values[index].raw_status;
    MotionInput & emulated = controller.motion_values[index].emulated;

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

    UpdateMotionState(controller.motion_state.motion[index], emulated, motion_sensitivity);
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

    for (const Common::ParamPackage & param : button_params)
    {
        if (param.Has("engine"))
        {
            add_device(param);
        }
    }
    for (const Common::ParamPackage & param : stick_params)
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
    return new IParamPackageImpl(index < button_params.size() ? button_params[index] : Common::ParamPackage{});
}

IParamPackage * InputController::GetStickParam(uint32_t index) const
{
    return new IParamPackageImpl(index < stick_params.size() ? stick_params[index] : Common::ParamPackage{});
}

IParamPackage * InputController::GetMotionParam(uint32_t index) const
{
    return new IParamPackageImpl(index < motion_params.size() ? motion_params[index] : Common::ParamPackage{});
}

void InputController::SetButtonParam(uint32_t index, const IParamPackage & param)
{
    if (index >= button_params.size())
    {
        return;
    }
    button_params[index] = Common::ParamPackage(param);
    ReloadInput();
}

void InputController::SetStickParam(uint32_t index, const IParamPackage & param)
{
    if (index >= stick_params.size())
    {
        return;
    }
    stick_params[index] = Common::ParamPackage(param);
    ReloadInput();
}

void InputController::SetMotionParam(uint32_t index, const IParamPackage & param)
{
    if (index >= motion_params.size())
    {
        return;
    }
    motion_params[index] = Common::ParamPackage(param);
    ReloadInput();
}

void InputController::SetTrigger(const Common::Input::CallbackStatus & callback, std::size_t index, Common::UUID uuid)
{
    if (index >= controller.trigger_values.size())
    {
        return;
    }
    auto trigger_guard = SCOPE_GUARD
    {
        TriggerOnChange(ControllerTriggerType::Trigger);
    };
    std::scoped_lock lock{mutex};
    const Common::Input::TriggerStatus trigger_value = TransformToTrigger(callback);

    // Only read trigger values that have the same uuid or are pressed once
    if (controller.trigger_values[index].uuid != uuid)
    {
        if (!trigger_value.pressed.value)
        {
            trigger_guard.Cancel();
            return;
        }
    }

    controller.trigger_values[index] = trigger_value;
    controller.trigger_values[index].uuid = uuid;

    // Only GameCube controllers use the analog triggers, the operating system picks them
    const Common::Input::TriggerStatus & trigger = controller.trigger_values[index];
    switch ((PadTrigger)index)
    {
    case PadTrigger::LTrigger:
        controller.left_trigger = static_cast<s32>(trigger.analog.value * HID_TRIGGER_MAX);
        controller.left_trigger_pressed = trigger.pressed.value;
        break;
    case PadTrigger::RTrigger:
        controller.right_trigger = static_cast<s32>(trigger.analog.value * HID_TRIGGER_MAX);
        controller.right_trigger_pressed = trigger.pressed.value;
        break;
    case PadTrigger::NumTriggers:
        break;
    }
}

void InputController::SetColors(const Common::Input::CallbackStatus & callback, std::size_t index)
{
    if (index >= controller.color_values.size())
    {
        return;
    }
    auto trigger_guard = SCOPE_GUARD
    {
        TriggerOnChange(ControllerTriggerType::Color);
    };
    std::scoped_lock lock{mutex};
    controller.color_values[index] = TransformToColor(callback);

    if (controller.color_values[index].body == 0)
    {
        trigger_guard.Cancel();
    }
}

void InputController::SetBattery(const Common::Input::CallbackStatus & callback, std::size_t index)
{
    if (index >= controller.battery_values.size())
    {
        return;
    }
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::Battery);
    };
    std::scoped_lock lock{mutex};
    controller.battery_values[index] = TransformToBattery(callback);

    bool is_charging = false;
    bool is_powered = false;
    Core::HID::NpadBatteryLevel battery_level = Core::HID::NpadBatteryLevel::Empty;
    switch (controller.battery_values[index])
    {
    case Common::Input::BatteryLevel::Charging:
        is_charging = true;
        is_powered = true;
        battery_level = Core::HID::NpadBatteryLevel::Full;
        break;
    case Common::Input::BatteryLevel::Medium:
        battery_level = Core::HID::NpadBatteryLevel::High;
        break;
    case Common::Input::BatteryLevel::Low:
        battery_level = Core::HID::NpadBatteryLevel::Low;
        break;
    case Common::Input::BatteryLevel::Critical:
        battery_level = Core::HID::NpadBatteryLevel::Critical;
        break;
    case Common::Input::BatteryLevel::Empty:
        battery_level = Core::HID::NpadBatteryLevel::Empty;
        break;
    case Common::Input::BatteryLevel::None:
    case Common::Input::BatteryLevel::Full:
    default:
        is_powered = true;
        battery_level = Core::HID::NpadBatteryLevel::Full;
        break;
    }

    controller.battery_state[index] = {
        .is_powered = is_powered,
        .is_charging = is_charging,
        .battery_level = static_cast<uint32_t>(battery_level),
    };
}

void InputController::SetCamera(const Common::Input::CallbackStatus & callback)
{
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::IrSensor);
    };
    std::scoped_lock lock{mutex};
    controller.camera_values = TransformToCamera(callback);
    controller.camera_sample++;
}

void InputController::SetRingAnalog(const Common::Input::CallbackStatus & callback)
{
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::RingController);
    };
    std::scoped_lock lock{mutex};
    const StickStatus force_value = TransformToStick(callback);
    controller.ring_force = force_value.x.value;
}

void InputController::SetNfc(const Common::Input::CallbackStatus & callback)
{
    SCOPE_EXIT
    {
        TriggerOnChange(ControllerTriggerType::Nfc);
    };
    std::scoped_lock lock{mutex};
    controller.nfc_values = TransformToNfc(callback);
}

void InputController::GetState(InputControllerState & state) const
{
    std::scoped_lock lock{mutex};
    state.npad_buttons = static_cast<uint64_t>(controller.npad_button_state.raw & GetTurboButtonMask());
    state.debug_pad_buttons = controller.debug_pad_button_state.raw;
    state.home = controller.home;
    state.capture = controller.capture;
    state.left_stick = controller.left_stick;
    state.right_stick = controller.right_stick;
    state.left_trigger = controller.left_trigger;
    state.right_trigger = controller.right_trigger;
    state.left_trigger_pressed = controller.left_trigger_pressed;
    state.right_trigger_pressed = controller.right_trigger_pressed;
    static_assert(sizeof(state.motion) == sizeof(controller.motion_state.motion));
    std::memcpy(state.motion, controller.motion_state.motion, sizeof(state.motion));
    for (std::size_t index = 0; index < controller.color_values.size(); ++index)
    {
        const Common::Input::BodyColorStatus & color = controller.color_values[index];
        state.colors[index] = {
            .body = color.body,
            .buttons = color.buttons,
            .left_grip = color.left_grip,
            .right_grip = color.right_grip,
        };
    }
    for (std::size_t index = 0; index < controller.battery_state.size(); ++index)
    {
        state.battery[index] = controller.battery_state[index];
    }
    state.ring_force = controller.ring_force;
}

uint32_t InputController::GetCameraData(uint64_t & sample, InputCameraFormat & format, uint8_t * data, uint32_t dataSize) const
{
    std::scoped_lock lock{mutex};
    sample = controller.camera_sample;
    format = static_cast<InputCameraFormat>(controller.camera_values.format);
    const std::vector<u8> & camera_data = controller.camera_values.data;
    if (data != nullptr)
    {
        std::memcpy(data, camera_data.data(), std::min<std::size_t>(dataSize, camera_data.size()));
    }
    return static_cast<uint32_t>(camera_data.size());
}

void InputController::GetNfcStatus(InputNfcStatus & status) const
{
    std::scoped_lock lock{mutex};
    status.state = ToInputNfcState(controller.nfc_values.state);
    status.uuid_length = controller.nfc_values.uuid_length;
    status.protocol = controller.nfc_values.protocol;
    status.tag_type = controller.nfc_values.tag_type;
    static_assert(sizeof(status.uuid) == sizeof(controller.nfc_values.uuid));
    std::memcpy(status.uuid, controller.nfc_values.uuid.data(), sizeof(status.uuid));
}

bool InputController::SetVibration(InputDeviceIndex device, const InputVibration & vibration_value)
{
    const std::size_t index = static_cast<std::size_t>(device);
    if (!is_initialized || index >= static_cast<std::size_t>(Core::HID::DeviceIndex::MaxDeviceIndex) || !output_devices[index])
    {
        return false;
    }
    const Core::HID::VibrationValue vibration{
        .low_amplitude = vibration_value.low_amplitude,
        .low_frequency = vibration_value.low_frequency,
        .high_amplitude = vibration_value.high_amplitude,
        .high_frequency = vibration_value.high_frequency,
    };

    // Skip duplicated vibrations
    if (index < last_vibration_value.size())
    {
        if (last_vibration_value[index] == vibration)
        {
            return inputSettings.vibration_enabled;
        }
        last_vibration_value[index] = vibration;
    }

    if (!inputSettings.vibration_enabled)
    {
        return false;
    }

    const InputPlayer & player = inputSettings.players[player_index];
    const f32 strength = static_cast<f32>(player.vibration_strength) / 100.0f;

    if (!player.vibration_enabled)
    {
        return false;
    }

    if (!inputSettings.enable_accurate_vibrations && index < last_vibration_timepoint.size())
    {
        using std::chrono::duration_cast;
        using std::chrono::milliseconds;
        using std::chrono::steady_clock;

        const steady_clock::time_point now = steady_clock::now();

        // Filter out non-zero vibrations that are within 15ms of each other.
        if ((vibration.low_amplitude != 0.0f || vibration.high_amplitude != 0.0f) && duration_cast<milliseconds>(now - last_vibration_timepoint[index]) < milliseconds(15))
        {
            return false;
        }

        last_vibration_timepoint[index] = now;
    }

    // Exponential amplification is too strong at low amplitudes. Switch to a linear
    // amplification if strength is set below 0.7f
    const Common::Input::VibrationAmplificationType type = strength > 0.7f ? Common::Input::VibrationAmplificationType::Exponential : Common::Input::VibrationAmplificationType::Linear;
    const Common::Input::VibrationStatus status = {
        .low_amplitude = std::min(vibration.low_amplitude * strength, 1.0f),
        .low_frequency = vibration.low_frequency,
        .high_amplitude = std::min(vibration.high_amplitude * strength, 1.0f),
        .high_frequency = vibration.high_frequency,
        .type = type,
    };

    // Send vibrations to Android's input overlay
    output_devices[OutputAndroid]->SetVibration(status);

    return output_devices[index]->SetVibration(status) == Common::Input::DriverResult::Success;
}

bool InputController::IsVibrationEnabled(InputDeviceIndex device) const
{
    const std::size_t index = static_cast<std::size_t>(device);
    if (!is_initialized || !inputSettings.players[player_index].vibration_enabled)
    {
        return false;
    }
    if (index >= output_devices.size() || !output_devices[index])
    {
        return false;
    }
    return output_devices[index]->IsVibrationEnabled();
}

InputDriverResult InputController::SetPollingMode(InputDeviceIndex device, InputPollingMode mode)
{
    const Common::Input::PollingMode polling_mode = static_cast<Common::Input::PollingMode>(mode);
    LOG_INFO(Input, "Set polling mode {}, device_index={}", polling_mode, static_cast<uint32_t>(device));

    if (!is_initialized)
    {
        return InputDriverResult::InvalidHandle;
    }

    std::unique_ptr<Common::Input::OutputDevice> & left_output_device = output_devices[OutputLeft];
    std::unique_ptr<Common::Input::OutputDevice> & right_output_device = output_devices[OutputRight];
    std::unique_ptr<Common::Input::OutputDevice> & nfc_output_device = output_devices[OutputVirtualNfc];

    if (device == InputDeviceIndex::Left)
    {
        controller.left_polling_mode = polling_mode;
        return ToInputResult(left_output_device->SetPollingMode(polling_mode));
    }

    if (device == InputDeviceIndex::Right)
    {
        controller.right_polling_mode = polling_mode;
        const Common::Input::DriverResult virtual_nfc_result = nfc_output_device->SetPollingMode(polling_mode);
        const Common::Input::DriverResult mapped_nfc_result = right_output_device->SetPollingMode(polling_mode);

        // Restore previous state
        if (mapped_nfc_result != Common::Input::DriverResult::Success)
        {
            right_output_device->SetPollingMode(Common::Input::PollingMode::Active);
        }

        if (virtual_nfc_result == Common::Input::DriverResult::Success)
        {
            return ToInputResult(virtual_nfc_result);
        }
        return ToInputResult(mapped_nfc_result);
    }

    controller.left_polling_mode = polling_mode;
    controller.right_polling_mode = polling_mode;
    left_output_device->SetPollingMode(polling_mode);
    right_output_device->SetPollingMode(polling_mode);
    nfc_output_device->SetPollingMode(polling_mode);
    return InputDriverResult::Success;
}

bool InputController::SetCameraFormat(InputCameraFormat format)
{
    const Common::Input::CameraFormat camera_format = static_cast<Common::Input::CameraFormat>(format);
    LOG_INFO(Input, "Set camera format {}", static_cast<uint32_t>(format));

    if (!is_initialized)
    {
        return false;
    }

    if (output_devices[OutputRight]->SetCameraFormat(camera_format) == Common::Input::DriverResult::Success)
    {
        return true;
    }

    // Fallback to Qt camera if native device doesn't have support
    return output_devices[OutputCamera]->SetCameraFormat(camera_format) == Common::Input::DriverResult::Success;
}

void InputController::SetLedPattern(bool led1, bool led2, bool led3, bool led4)
{
    if (!is_initialized)
    {
        return;
    }

    const Common::Input::LedStatus status = {
        .led_1 = led1,
        .led_2 = led2,
        .led_3 = led3,
        .led_4 = led4,
    };
    for (std::unique_ptr<Common::Input::OutputDevice> & device : output_devices)
    {
        if (device)
        {
            device->SetLED(status);
        }
    }
}

void InputController::SetGyroscopeZeroDriftMode(InputGyroscopeZeroDriftMode mode)
{
    std::scoped_lock lock{mutex};
    for (ControllerMotionInfo & motion : controller.motion_values)
    {
        switch (mode)
        {
        case InputGyroscopeZeroDriftMode::Loose:
            motion_sensitivity = MotionInput::IsAtRestLoose;
            motion.emulated.SetGyroThreshold(MotionInput::ThresholdLoose);
            break;
        case InputGyroscopeZeroDriftMode::Tight:
            motion_sensitivity = MotionInput::IsAtRestTight;
            motion.emulated.SetGyroThreshold(MotionInput::ThresholdTight);
            break;
        case InputGyroscopeZeroDriftMode::Standard:
        default:
            motion_sensitivity = MotionInput::IsAtRestStandard;
            motion.emulated.SetGyroThreshold(MotionInput::ThresholdStandard);
            break;
        }
    }
}

InputNfcState InputController::SupportsNfc() const
{
    if (!is_initialized)
    {
        return InputNfcState::NotSupported;
    }
    return ToInputNfcState(output_devices[OutputVirtualNfc]->SupportsNfc());
}

bool InputController::StartNfcPolling()
{
    if (!is_initialized)
    {
        return false;
    }

    const Common::Input::NfcState device_result = output_devices[OutputRight]->StartNfcPolling();
    const Common::Input::NfcState virtual_device_result = output_devices[OutputVirtualNfc]->StartNfcPolling();

    return device_result == Common::Input::NfcState::Success || virtual_device_result == Common::Input::NfcState::Success;
}

bool InputController::StopNfcPolling()
{
    if (!is_initialized)
    {
        return false;
    }

    const Common::Input::NfcState device_result = output_devices[OutputRight]->StopNfcPolling();
    const Common::Input::NfcState virtual_device_result = output_devices[OutputVirtualNfc]->StopNfcPolling();

    return device_result == Common::Input::NfcState::Success || virtual_device_result == Common::Input::NfcState::Success;
}

bool InputController::ReadAmiiboData(uint8_t * data, uint32_t dataSize, uint32_t & readSize)
{
    readSize = 0;
    if (!is_initialized)
    {
        return false;
    }

    std::vector<u8> amiibo;
    if (output_devices[OutputRight]->ReadAmiiboData(amiibo) != Common::Input::NfcState::Success &&
        output_devices[OutputVirtualNfc]->ReadAmiiboData(amiibo) != Common::Input::NfcState::Success)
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
    if (!is_initialized || data == nullptr)
    {
        return false;
    }

    const std::vector<u8> nfc_data(data, data + dataSize);
    if (output_devices[OutputRight]->SupportsNfc() != Common::Input::NfcState::NotSupported)
    {
        return output_devices[OutputRight]->WriteNfcData(nfc_data) == Common::Input::NfcState::Success;
    }
    return output_devices[OutputVirtualNfc]->WriteNfcData(nfc_data) == Common::Input::NfcState::Success;
}

bool InputController::ReadMifareData(const InputMifareRequest & request, InputMifareRequest & outData)
{
    if (!is_initialized)
    {
        return false;
    }

    const Common::Input::MifareRequest mifare_request = ToMifareRequest(request);
    Common::Input::MifareRequest out_request{};
    if (output_devices[OutputRight]->ReadMifareData(mifare_request, out_request) != Common::Input::NfcState::Success &&
        output_devices[OutputVirtualNfc]->ReadMifareData(mifare_request, out_request) != Common::Input::NfcState::Success)
    {
        return false;
    }
    std::memcpy(&outData, &out_request, sizeof(outData));
    return true;
}

bool InputController::WriteMifareData(const InputMifareRequest & request)
{
    if (!is_initialized)
    {
        return false;
    }

    const Common::Input::MifareRequest mifare_request = ToMifareRequest(request);
    if (output_devices[OutputRight]->WriteMifareData(mifare_request) == Common::Input::NfcState::Success)
    {
        return true;
    }
    return output_devices[OutputVirtualNfc]->WriteMifareData(mifare_request) == Common::Input::NfcState::Success;
}

void InputController::RegisterCallback(ControllerEventCallback callback, void * userData)
{
    std::scoped_lock lock{callback_mutex};
    callback_list.emplace_back(callback, userData);
}

void InputController::UnregisterCallback(ControllerEventCallback callback, void * userData)
{
    std::scoped_lock lock{callback_mutex};
    for (std::vector<std::pair<ControllerEventCallback, void *>>::iterator it = callback_list.begin(); it != callback_list.end(); ++it)
    {
        if (it->first == callback && it->second == userData)
        {
            callback_list.erase(it);
            return;
        }
    }
}

void InputController::TriggerOnChange(ControllerTriggerType type)
{
    std::scoped_lock lock{callback_mutex};
    for (const std::pair<ControllerEventCallback, void *> & callback : callback_list)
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

    std::scoped_lock lock{mutex};
    const uint32_t toCopy = std::min(num_buttons, (uint32_t)controller.button_values.size());
    for (uint32_t i = 0; i < toCopy; ++i)
    {
        const Common::Input::ButtonStatus & src = controller.button_values[i];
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
    std::scoped_lock lock{mutex};
    return controller.stick_values;
}

void InputController::StatusUpdate()
{
    turbo_button_state = (turbo_button_state + 1) % (TURBO_BUTTON_DELAY * 2);

    std::array<bool, (size_t)NativeMotionValues::NumMotions> force_update{};
    {
        std::scoped_lock lock{mutex};
        for (std::size_t index = 0; index < force_update.size(); ++index)
        {
            force_update[index] = controller.motion_values[index].raw_status.force_update;
        }
    }

    // Some drivers like key motion need constant refreshing
    for (std::size_t index = 0; index < motion_devices.size(); ++index)
    {
        const InputDevicePtr & device = motion_devices[index];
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

Core::HID::NpadButton InputController::GetTurboButtonMask() const
{
    // Apply no mask when disabled
    if (turbo_button_state < TURBO_BUTTON_DELAY)
    {
        return Core::HID::NpadButton::All;
    }

    Core::HID::NpadButtonState button_mask{};
    for (std::size_t index = 0; index < controller.button_values.size(); ++index)
    {
        if (!controller.button_values[index].turbo)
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

    return static_cast<Core::HID::NpadButton>(~button_mask.raw);
}

} // namespace InputModule
