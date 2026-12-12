// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <mutex>
#include <unordered_map>

#include "device_interface.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/param_package.h"
#include "yuzu_common/uuid.h"
#include <nxemu-module-spec/input.h>

// Pad Identifier of data source
struct PadIdentifier
{
    Common::UUID guid{};
    std::size_t port{};
    std::size_t pad{};

    friend constexpr bool operator==(const PadIdentifier &, const PadIdentifier &) = default;
};

// Basic motion data containing data from the sensors and a timestamp in microseconds
struct BasicMotion
{
    float gyro_x{};
    float gyro_y{};
    float gyro_z{};
    float accel_x{};
    float accel_y{};
    float accel_z{};
    u64 delta_timestamp{};
};

// Types of input that are stored in the engine
enum class EngineInputType
{
    None,
    Analog,
    Battery,
    Button,
    Camera,
    Color,
    HatButton,
    Motion,
    Nfc,
};

struct VibrationRequest
{
    PadIdentifier identifier;
    VibrationStatus vibration;
};

namespace std
{
// Hash used to create lists from PadIdentifier data
template <>
struct hash<PadIdentifier>
{
    size_t operator()(const PadIdentifier & pad_id) const noexcept
    {
        u64 hash_value = pad_id.guid.Hash();
        hash_value ^= (static_cast<u64>(pad_id.port) << 32);
        hash_value ^= static_cast<u64>(pad_id.pad);
        return static_cast<size_t>(hash_value);
    }
};

} // namespace std

using AnalogMapping = std::unordered_map<NativeAnalogValues, Common::ParamPackage>;
using ButtonMapping = std::unordered_map<NativeButtonValues, Common::ParamPackage>;
using MotionMapping = std::unordered_map<NativeMotionValues, Common::ParamPackage>;

// Data from the engine and device needed for creating a ParamPackage
struct MappingData
{
    std::string engine{};
    PadIdentifier pad{};
    EngineInputType type{};
    int index{};
    bool button_value{};
    std::string hat_name{};
    f32 axis_value{};
    BasicMotion motion_value{};
};

// Triggered if data changed on the controller
struct UpdateCallback
{
    std::function<void()> on_change;
};

// Triggered if data changed on the controller and the engine is on configuring mode
struct MappingCallback
{
    std::function<void(const MappingData &)> on_data;
};

// Input Identifier of data source
struct InputIdentifier
{
    PadIdentifier identifier;
    EngineInputType type;
    int index;
    UpdateCallback callback;
};

class InputEngine
{
public:
    explicit InputEngine(std::string input_engine_) :
        m_inputEngine{std::move(input_engine_)}
    {
    }

    virtual ~InputEngine() = default;

    // Enable configuring mode for mapping
    void BeginConfiguration();

    // Disable configuring mode for mapping
    void EndConfiguration();

    // Sets a led pattern for a controller
    virtual InputDriverResult SetLeds([[maybe_unused]] const PadIdentifier & identifier, [[maybe_unused]] const LedStatus & led_status)
    {
        return InputDriverResult::NotSupported;
    }

    // Sets rumble to a controller
    virtual InputDriverResult SetVibration([[maybe_unused]] const PadIdentifier & identifier, [[maybe_unused]] const VibrationStatus & vibration)
    {
        return InputDriverResult::NotSupported;
    }

    // Returns true if device supports vibrations
    virtual bool IsVibrationEnabled([[maybe_unused]] const PadIdentifier & identifier)
    {
        return false;
    }

    // Sets polling mode to a controller
    virtual InputDriverResult SetPollingMode([[maybe_unused]] const PadIdentifier & identifier, [[maybe_unused]] const InputPollingMode polling_mode)
    {
        return InputDriverResult::NotSupported;
    }

    // Sets camera format to a controller
    virtual InputDriverResult SetCameraFormat([[maybe_unused]] const PadIdentifier & identifier, [[maybe_unused]] InputCameraFormat camera_format)
    {
        return InputDriverResult::NotSupported;
    }

    // Returns success if nfc is supported
    virtual InputNfcState SupportsNfc([[maybe_unused]] const PadIdentifier & identifier) const
    {
        return InputNfcState::NotSupported;
    }

    // Start scanning for nfc tags
    virtual InputNfcState StartNfcPolling([[maybe_unused]] const PadIdentifier & identifier_)
    {
        return InputNfcState::NotSupported;
    }

    // Start scanning for nfc tags
    virtual InputNfcState StopNfcPolling([[maybe_unused]] const PadIdentifier & identifier_)
    {
        return InputNfcState::NotSupported;
    }

    // Reads data from amiibo tag
    virtual InputNfcState ReadAmiiboData([[maybe_unused]] const PadIdentifier & identifier_, [[maybe_unused]] std::vector<u8> & out_data)
    {
        return InputNfcState::NotSupported;
    }

    // Writes data to an nfc tag
    virtual InputNfcState WriteNfcData([[maybe_unused]] const PadIdentifier & identifier, [[maybe_unused]] const std::vector<u8> & data)
    {
        return InputNfcState::NotSupported;
    }

    // Reads data from mifare tag
    virtual InputNfcState ReadMifareData([[maybe_unused]] const PadIdentifier & identifier_, [[maybe_unused]] const InputMifareRequest & request, [[maybe_unused]] InputMifareRequest & out_data)
    {
        return InputNfcState::NotSupported;
    }

    // Write data to mifare tag
    virtual InputNfcState WriteMifareData([[maybe_unused]] const PadIdentifier & identifier_, [[maybe_unused]] const InputMifareRequest & request)
    {
        return InputNfcState::NotSupported;
    }

    [[nodiscard]] const std::string & GetEngineName() const;

    virtual std::vector<Common::ParamPackage> GetInputDevices() const
    {
        return {};
    }

    virtual ButtonMapping GetButtonMappingForDevice([[maybe_unused]] const IParamPackage & params)
    {
        return {};
    }

    virtual AnalogMapping GetAnalogMappingForDevice([[maybe_unused]] const IParamPackage & params)
    {
        return {};
    }

    virtual MotionMapping GetMotionMappingForDevice([[maybe_unused]] const IParamPackage & params)
    {
        return {};
    }

    virtual ButtonNames GetUIName([[maybe_unused]] const IParamPackage & params) const
    {
        return ButtonNames::Engine;
    }

    virtual u8 GetHatButtonId([[maybe_unused]] const std::string & direction_name) const
    {
        return 0;
    }

    void PreSetController(const PadIdentifier & identifier);
    void PreSetButton(const PadIdentifier & identifier, int button);
    void PreSetHatButton(const PadIdentifier & identifier, int button);
    void PreSetAxis(const PadIdentifier & identifier, int axis);
    void PreSetMotion(const PadIdentifier & identifier, int motion);
    void ResetButtonState();
    void ResetAnalogState();

    bool GetButton(const PadIdentifier & identifier, int button) const;
    bool GetHatButton(const PadIdentifier & identifier, int button, u8 direction) const;
    f32 GetAxis(const PadIdentifier & identifier, int axis) const;
    BatteryLevel GetBattery(const PadIdentifier & identifier) const;
    InputBodyColor GetColor(const PadIdentifier & identifier) const;
    BasicMotion GetMotion(const PadIdentifier & identifier, int motion) const;
    CameraStatus GetCamera(const PadIdentifier & identifier) const;
    InputNfcStatus GetNfc(const PadIdentifier & identifier) const;

    int SetCallback(InputIdentifier input_identifier);
    void SetMappingCallback(MappingCallback callback);
    void DeleteCallback(int key);

protected:
    void SetButton(const PadIdentifier & identifier, int button, bool value);
    void SetHatButton(const PadIdentifier & identifier, int button, u8 value);
    void SetAxis(const PadIdentifier & identifier, int axis, f32 value);
    void SetBattery(const PadIdentifier & identifier, BatteryLevel value);
    void SetColor(const PadIdentifier & identifier, InputBodyColor value);
    void SetMotion(const PadIdentifier & identifier, int motion, const BasicMotion & value);
    void SetCamera(const PadIdentifier & identifier, const CameraStatus & value);
    void SetNfc(const PadIdentifier & identifier, const InputNfcStatus & value);

    virtual std::string GetHatButtonName([[maybe_unused]] u8 direction_value) const
    {
        return "Unknown";
    }

private:
    struct ControllerData
    {
        std::unordered_map<int, bool> buttons;
        std::unordered_map<int, u8> hat_buttons;
        std::unordered_map<int, float> axes;
        std::unordered_map<int, BasicMotion> motions;
        BatteryLevel battery{};
        InputBodyColor color{};
        CameraStatus camera{};
        InputNfcStatus nfc{.state = InputNfcState::Unknown};
    };

    using ControllerMap = std::unordered_map<PadIdentifier, ControllerData>;
    using CallbackMap = std::unordered_map<int, InputIdentifier>;

    void TriggerOnButtonChange(const PadIdentifier & identifier, int button, bool value);
    void TriggerOnHatButtonChange(const PadIdentifier & identifier, int button, u8 value);
    void TriggerOnAxisChange(const PadIdentifier & identifier, int axis, f32 value);
    void TriggerOnBatteryChange(const PadIdentifier & identifier, BatteryLevel value);
    void TriggerOnColorChange(const PadIdentifier & identifier, InputBodyColor value);
    void TriggerOnMotionChange(const PadIdentifier & identifier, int motion, const BasicMotion & value);
    void TriggerOnCameraChange(const PadIdentifier & identifier, const CameraStatus & value);
    void TriggerOnNfcChange(const PadIdentifier & identifier, const InputNfcStatus & value);

    bool IsInputIdentifierEqual(const InputIdentifier & input_identifier, const PadIdentifier & identifier, EngineInputType type, int index) const;

    mutable std::mutex m_mutex;
    mutable std::mutex m_mutexCallback;
    bool m_configuring{false};
    const std::string m_inputEngine;
    int m_lastCallbackKey = 0;
    ControllerMap m_controllerList;
    CallbackMap m_callbackList;
    MappingCallback m_mappingCallback;
};
