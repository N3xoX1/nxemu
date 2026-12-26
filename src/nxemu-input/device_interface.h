// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/uuid.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/param_package.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <nxemu-module-spec/input.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

enum class InputType
{
    None,
    Battery,
    Button,
    Stick,
    Analog,
    Trigger,
    Motion,
    Touch,
    Color,
    Vibration,
    Nfc,
    IrSensor,
};

enum class BatteryLevel : uint32_t
{
    None,
    Empty,
    Critical,
    Low,
    Medium,
    Full,
    Charging,
};

enum class VibrationAmplificationType
{
    Linear,
    Exponential,
};

struct ButtonStatus
{
    Common::UUID uuid{};
    bool value{};
};

using BatteryStatus = BatteryLevel;

struct TriggerStatus
{
    Common::UUID uuid{};
    AnalogStatus analog{};
    ButtonStatus pressed{};
};

struct MotionSensor
{
    AnalogStatus x{};
    AnalogStatus y{};
    AnalogStatus z{};
};

struct MotionStatus
{
    // Full rotations per second
    MotionSensor gyro{};
    // G
    MotionSensor accel{};
    // Microseconds since the last sample
    uint64_t delta_timestamp{};
    bool force_update{};
};

struct TouchStatus
{
    ButtonStatus pressed{};
    AnalogStatus x{};
    AnalogStatus y{};
    int id{};
};

struct VibrationStatus
{
    float low_amplitude{};
    float low_frequency{};
    float high_amplitude{};
    float high_frequency{};
    VibrationAmplificationType type;
};

struct LedStatus
{
    bool led_1{};
    bool led_2{};
    bool led_3{};
    bool led_4{};
};

struct CameraStatus
{
    InputCameraFormat format{InputCameraFormat::None};
    std::vector<uint8_t> data{};
};

struct CallbackStatus
{
    InputType type{InputType::None};
    ButtonStatus button_status{};
    StickStatus stick_status{};
    AnalogStatus analog_status{};
    TriggerStatus trigger_status{};
    MotionStatus motion_status{};
    TouchStatus touch_status{};
    InputBodyColor color_status{};
    BatteryStatus battery_status{};
    VibrationStatus vibration_status{};
    InputCameraFormat camera_status{InputCameraFormat::None};
    InputNfcStatus nfc_status{.state = InputNfcState::Unknown};
    std::vector<uint8_t> raw_data{};
};

struct InputCallback
{
    std::function<void(const CallbackStatus &)> on_change;
};

class InputDevice
{
public:
    virtual ~InputDevice() = default;

    virtual void ForceUpdate()
    {
    }

    void SetCallback(InputCallback callback_)
    {
        m_callback = std::move(callback_);
    }

    void TriggerOnChange(const CallbackStatus & status)
    {
        if (m_callback.on_change)
        {
            m_callback.on_change(status);
        }
    }

private:
    InputCallback m_callback;
};

class OutputDevice
{
public:
    virtual ~OutputDevice() = default;

    virtual InputDriverResult SetLED([[maybe_unused]] const LedStatus & led_status)
    {
        return InputDriverResult::NotSupported;
    }

    virtual InputDriverResult SetVibration([[maybe_unused]] const VibrationStatus & vibration_status)
    {
        return InputDriverResult::NotSupported;
    }

    virtual bool IsVibrationEnabled()
    {
        return false;
    }

    virtual InputDriverResult SetPollingMode([[maybe_unused]] InputPollingMode polling_mode)
    {
        return InputDriverResult::NotSupported;
    }

    virtual InputDriverResult SetCameraFormat([[maybe_unused]] InputCameraFormat camera_format)
    {
        return InputDriverResult::NotSupported;
    }

    virtual InputNfcState SupportsNfc() const
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState StartNfcPolling()
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState StopNfcPolling()
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState ReadAmiiboData([[maybe_unused]] std::vector<uint8_t> & out_data)
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState WriteNfcData([[maybe_unused]] const std::vector<uint8_t> & data)
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState ReadMifareData([[maybe_unused]] const InputMifareRequest & request, [[maybe_unused]] InputMifareRequest & out_data)
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState WriteMifareData([[maybe_unused]] const InputMifareRequest & request)
    {
        return InputNfcState::NotSupported;
    }
};

template <typename InputDeviceType>
class DeviceFactory
{
public:
    virtual ~DeviceFactory() = default;
    virtual std::unique_ptr<InputDeviceType> Create(const Common::ParamPackage &) = 0;
};

template <typename InputDeviceType>
using DeviceFactoryListType = std::unordered_map<std::string, std::shared_ptr<DeviceFactory<InputDeviceType>>>;

template <typename InputDeviceType>
struct DeviceFactoryList
{
    static DeviceFactoryListType<InputDeviceType> list;
};

template <typename InputDeviceType>
DeviceFactoryListType<InputDeviceType> DeviceFactoryList<InputDeviceType>::list;

template <typename InputDeviceType>
void RegisterDeviceFactory(const std::string & name, std::shared_ptr<DeviceFactory<InputDeviceType>> factory)
{
    std::pair<std::string, std::shared_ptr<DeviceFactory<InputDeviceType>>> pair = std::make_pair(name, std::move(factory));
    if (!DeviceFactoryList<InputDeviceType>::list.insert(std::move(pair)).second)
    {
        LOG_ERROR(Input, "Factory '{}' already registered", name);
    }
}

inline void RegisterInputFactory(const std::string & name, std::shared_ptr<DeviceFactory<InputDevice>> factory)
{
    RegisterDeviceFactory<InputDevice>(name, std::move(factory));
}

inline void RegisterOutputFactory(const std::string & name, std::shared_ptr<DeviceFactory<OutputDevice>> factory)
{
    RegisterDeviceFactory<OutputDevice>(name, std::move(factory));
}

template <typename InputDeviceType>
void UnregisterDeviceFactory(const std::string & name)
{
    if (DeviceFactoryList<InputDeviceType>::list.erase(name) == 0)
    {
        LOG_ERROR(Input, "Factory '{}' not registered", name);
    }
}

inline void UnregisterInputFactory(const std::string & name)
{
    UnregisterDeviceFactory<InputDevice>(name);
}

inline void UnregisterOutputFactory(const std::string & name)
{
    UnregisterDeviceFactory<OutputDevice>(name);
}

template <typename InputDeviceType>
std::unique_ptr<InputDeviceType> CreateDeviceFromString(const std::string & params)
{
    const Common::ParamPackage package(params);
    const std::string engine = package.Get("engine", "null");
    const DeviceFactoryListType<InputDeviceType> & factory_list = DeviceFactoryList<InputDeviceType>::list;
    const typename DeviceFactoryListType<InputDeviceType>::const_iterator pair = factory_list.find(engine);
    if (pair == factory_list.end())
    {
        if (engine != "null")
        {
            LOG_ERROR(Input, "Unknown engine name: {}", engine);
        }
        return std::make_unique<InputDeviceType>();
    }
    return pair->second->Create(package);
}

inline std::unique_ptr<InputDevice> CreateInputDeviceFromString(const std::string & params)
{
    return CreateDeviceFromString<InputDevice>(params);
}

inline std::unique_ptr<OutputDevice> CreateOutputDeviceFromString(const std::string & params)
{
    return CreateDeviceFromString<OutputDevice>(params);
}

template <typename InputDeviceType>
std::unique_ptr<InputDeviceType> CreateDevice(const Common::ParamPackage & package)
{
    const std::string engine = package.Get("engine", "null");
    const DeviceFactoryListType<InputDeviceType> & factory_list = DeviceFactoryList<InputDeviceType>::list;
    const typename DeviceFactoryListType<InputDeviceType>::const_iterator pair = factory_list.find(engine);
    if (pair == factory_list.end())
    {
        if (engine != "null")
        {
            LOG_ERROR(Input, "Unknown engine name: {}", engine);
        }
        return std::make_unique<InputDeviceType>();
    }
    return pair->second->Create(package);
}

inline std::unique_ptr<InputDevice> CreateInputDevice(const Common::ParamPackage & package)
{
    return CreateDevice<InputDevice>(package);
}

inline std::unique_ptr<OutputDevice> CreateOutputDevice(const Common::ParamPackage & package)
{
    return CreateDevice<OutputDevice>(package);
}
