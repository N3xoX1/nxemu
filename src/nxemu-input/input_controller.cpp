// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <functional>

#include "input_controller.h"
#include "input_settings.h"
#include "yuzu_common/polyfill_ranges.h"

namespace
{
// Identifies input from the virtual gamepad
constexpr Common::UUID VIRTUAL_GAMEPAD_UUID = Common::UUID{{0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x7, 0xFF, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0}};

template <typename Devices, typename OnChange>
void ConnectDevices(Devices & devices, const OnChange & on_change)
{
    for (std::size_t index = 0; index < devices.size(); ++index)
    {
        if (!devices[index])
        {
            continue;
        }
        devices[index]->SetCallback({
            .on_change = [on_change, index](const CallbackStatus & callback) { on_change(callback, index); },
        });
    }
}

// Also passes on_change the uuid of the device each change came from
template <typename Devices, typename Params, typename OnChange>
void ConnectDevices(Devices & devices, const Params & params, const OnChange & on_change)
{
    for (std::size_t index = 0; index < devices.size(); ++index)
    {
        if (!devices[index])
        {
            continue;
        }
        const Common::UUID uuid{params[index].Get("guid", "")};
        devices[index]->SetCallback({
            .on_change = [on_change, index, uuid](const CallbackStatus & callback) { on_change(callback, index, uuid); },
        });
    }
}

template <typename Devices>
void ForceUpdateDevices(const Devices & devices)
{
    for (const typename Devices::value_type & device : devices)
    {
        if (device)
        {
            device->ForceUpdate();
        }
    }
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
    ConnectDevices(m_buttonDevices, m_buttonParams, std::bind_front(&InputController::SetButton, this));
    ForceUpdateDevices(m_buttonDevices);
    ConnectDevices(m_stickDevices, m_stickParams, std::bind_front(&InputController::SetStick, this));
    ForceUpdateDevices(m_stickDevices);
    ConnectDevices(m_triggerDevices, m_triggerParams, std::bind_front(&InputController::SetTrigger, this));
    ForceUpdateDevices(m_triggerDevices);
    ConnectDevices(m_batteryDevices, std::bind_front(&InputController::SetBattery, this));
    ForceUpdateDevices(m_batteryDevices);
    ConnectDevices(m_colorDevices, std::bind_front(&InputController::SetColors, this));
    ForceUpdateDevices(m_colorDevices);

    // Motion devices restore their motion state instead of being force updated
    ConnectDevices(m_motionDevices, std::bind_front(&InputController::SetMotion, this));
    for (std::size_t index = 0; index < m_motionDevices.size(); ++index)
    {
        if (!m_motionDevices[index])
        {
            continue;
        }
        std::scoped_lock lock{m_mutex};
        MotionInput & emulated_motion = m_controller.motion_values[index].emulated;
        emulated_motion.ResetRotations();
        emulated_motion.ResetQuaternion();
        UpdateMotionState(index);
    }

    ConnectDevices(m_cameraDevices, [this](const CallbackStatus & callback, std::size_t) { SetCamera(callback); });
    ForceUpdateDevices(m_cameraDevices);
    ConnectDevices(m_ringAnalogDevices, [this](const CallbackStatus & callback, std::size_t) { SetRingAnalog(callback); });
    ForceUpdateDevices(m_ringAnalogDevices);
    ConnectDevices(m_nfcDevices, [this](const CallbackStatus & callback, std::size_t) { SetNfc(callback); });
    ForceUpdateDevices(m_nfcDevices);

    // Register virtual devices. No need to force update
    ConnectDevices(m_virtualButtonDevices, [this](const CallbackStatus & callback, std::size_t index) { SetButton(callback, index, VIRTUAL_GAMEPAD_UUID); });
    ConnectDevices(m_virtualStickDevices, [this](const CallbackStatus & callback, std::size_t index) { SetStick(callback, index, VIRTUAL_GAMEPAD_UUID); });
    ConnectDevices(m_virtualMotionDevices, std::bind_front(&InputController::SetMotion, this));

    m_turboButtonState = 0;
    m_isInitialized = true;
}

void InputController::UnloadInput()
{
    m_isInitialized = false;
    std::ranges::fill(m_buttonDevices, nullptr);
    std::ranges::fill(m_stickDevices, nullptr);
    std::ranges::fill(m_motionDevices, nullptr);
    std::ranges::fill(m_triggerDevices, nullptr);
    std::ranges::fill(m_batteryDevices, nullptr);
    std::ranges::fill(m_colorDevices, nullptr);
    std::ranges::fill(m_outputDevices, nullptr);
    std::ranges::fill(m_virtualButtonDevices, nullptr);
    std::ranges::fill(m_virtualStickDevices, nullptr);
    std::ranges::fill(m_virtualMotionDevices, nullptr);
    std::ranges::fill(m_cameraDevices, nullptr);
    std::ranges::fill(m_ringAnalogDevices, nullptr);
    std::ranges::fill(m_nfcDevices, nullptr);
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
