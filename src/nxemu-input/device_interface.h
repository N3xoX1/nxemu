// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/logging/log.h"
#include "yuzu_common/param_package.h"
#include "yuzu_common/uuid.h"
#include <functional>
#include <memory>
#include <nxemu-module-spec/input.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// Type of data that is expected to receive or send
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

// Internal battery charge level
enum class BatteryLevel : u32
{
    None,
    Empty,
    Critical,
    Low,
    Medium,
    Full,
    Charging,
};

// Hint for amplification curve to be used
enum class VibrationAmplificationType
{
    Linear,
    Exponential,
};

// Button data
struct ButtonStatus
{
    Common::UUID uuid{};
    bool value{};
    // Invert value of the button
    bool inverted{};
    // Press once to activate, press again to release
    bool toggle{};
    // Spams the button when active
    bool turbo{};
    // Internal lock for the toggle status
    bool locked{};
};

// Internal battery data
using BatteryStatus = BatteryLevel;

// Analog and digital trigger data
struct TriggerStatus
{
    Common::UUID uuid{};
    AnalogStatus analog{};
    ButtonStatus pressed{};
};

// 3D vector representing motion input
struct MotionSensor
{
    AnalogStatus x{};
    AnalogStatus y{};
    AnalogStatus z{};
};

// Motion data used to calculate controller orientation
struct MotionStatus
{
    // Gyroscope vector measurement in radians/s.
    MotionSensor gyro{};
    // Acceleration vector measurement in G force
    MotionSensor accel{};
    // Time since last measurement in microseconds
    u64 delta_timestamp{};
    // Request to update after reading the value
    bool force_update{};
};

// Data of a single point on a touch screen
struct TouchStatus
{
    ButtonStatus pressed{};
    AnalogStatus x{};
    AnalogStatus y{};
    int id{};
};

// HD rumble data
struct VibrationStatus
{
    f32 low_amplitude{};
    f32 low_frequency{};
    f32 high_amplitude{};
    f32 high_frequency{};
    VibrationAmplificationType type;
};

// Physical controller LED pattern
struct LedStatus
{
    bool led_1{};
    bool led_2{};
    bool led_3{};
    bool led_4{};
};

// Raw data from camera
struct CameraStatus
{
    InputCameraFormat format{InputCameraFormat::None};
    std::vector<u8> data{};
};

// Callback data consisting of an input type and the equivalent data status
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
    std::vector<u8> raw_data{};
};

// Triggered once every input change
struct InputCallback
{
    std::function<void(const CallbackStatus &)> on_change;
};

/// An abstract class template for an input device (a button, an analog input, etc.).
class InputDevice
{
public:
    virtual ~InputDevice() = default;

    // Force input device to update data regardless of the current state
    virtual void ForceUpdate()
    {
    }

    // Sets the function to be triggered when input changes
    void SetCallback(InputCallback callback_)
    {
        m_callback = std::move(callback_);
    }

    // Triggers the function set in the callback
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

/// An abstract class template for an output device (rumble, LED pattern, polling mode).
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

    virtual InputNfcState ReadAmiiboData([[maybe_unused]] std::vector<u8> & out_data)
    {
        return InputNfcState::NotSupported;
    }

    virtual InputNfcState WriteNfcData([[maybe_unused]] const std::vector<u8> & data)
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

/// An abstract class template for a factory that can create input devices.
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

/**
 * Registers an input device factory.
 * @tparam InputDeviceType the type of input devices the factory can create
 * @param name the name of the factory. Will be used to match the "engine" parameter when creating
 *     a device
 * @param factory the factory object to register
 */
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

/**
 * Unregisters an input device factory.
 * @tparam InputDeviceType the type of input devices the factory can create
 * @param name the name of the factory to unregister
 */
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

/**
 * Create an input device from given parameters.
 * @tparam InputDeviceType the type of input devices to create
 * @param params a serialized ParamPackage string that contains all parameters for creating the
 * device
 */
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

/**
 * Create an input device from given parameters.
 * @tparam InputDeviceType the type of input devices to create
 * @param package A ParamPackage that contains all parameters for creating the device
 */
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
