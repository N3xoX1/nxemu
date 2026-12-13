// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "device_interface.h"
#include "motion_input.h"
#include "switch_hid_types.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/param_package.h"
#include <nxemu-module-spec/input.h>

// The host side of one emulated controller: the player settings, the mapped devices and the state
// they produce. The operating system owns the live Switch side (npad style, connected state,
// supported styles) and reads its starting values from the player settings.
class InputController :
    public IInputController,
    public IInputMapping
{
public:
    explicit InputController(uint32_t player_index);
    ~InputController();

    YUZU_NON_COPYABLE(InputController);
    YUZU_NON_MOVEABLE(InputController);

    /// Removes all callbacks created from input devices
    void UnloadInput();

    // IInputController
    void GetState(InputControllerState & state) const override;
    void StatusUpdate() override;
    uint32_t GetCameraData(uint64_t & sample, InputCameraFormat & format, uint8_t * data, uint32_t dataSize) const override;
    void GetNfcStatus(InputNfcStatus & status) const override;
    bool SetVibration(InputDeviceIndex device, const InputVibration & vibration) override;
    bool IsVibrationEnabled(InputDeviceIndex device) const override;
    InputDriverResult SetPollingMode(InputDeviceIndex device, InputPollingMode polling_mode) override;
    bool SetCameraFormat(InputCameraFormat format) override;
    void SetLedPattern(bool led1, bool led2, bool led3, bool led4) override;
    void SetGyroscopeZeroDriftMode(InputGyroscopeZeroDriftMode mode) override;
    InputNfcState SupportsNfc() const override;
    bool StartNfcPolling() override;
    bool StopNfcPolling() override;
    bool ReadAmiiboData(uint8_t * data, uint32_t dataSize, uint32_t & readSize) override;
    bool WriteNfcData(const uint8_t * data, uint32_t dataSize) override;
    bool ReadMifareData(const InputMifareRequest & request, InputMifareRequest & outData) override;
    bool WriteMifareData(const InputMifareRequest & request) override;
    void RegisterCallback(ControllerEventCallback callback, void * userData) override;
    void UnregisterCallback(ControllerEventCallback callback, void * userData) override;
    void GetPlayerConfig(InputPlayerConfig & config) const override;
    void SetPlayerConfig(const InputPlayerConfig & config) override;
    void ReloadFromSettings() override;
    void SaveCurrentConfig() override;

    // IInputMapping
    IParamPackageList * GetMappedDevices() const override;
    IParamPackage * GetButtonParam(uint32_t index) const override;
    IParamPackage * GetStickParam(uint32_t index) const override;
    IParamPackage * GetMotionParam(uint32_t index) const override;
    void SetButtonParam(uint32_t index, const IParamPackage & param) override;
    void SetStickParam(uint32_t index, const IParamPackage & param) override;
    void SetMotionParam(uint32_t index, const IParamPackage & param) override;
    void GetButtonsStatus(button_status_t * buttons, uint32_t count) const override;
    SticksValues GetSticksValues() const override;

private:
    static constexpr std::size_t MAX_EMULATED_CONTROLLERS = 2;
    static constexpr std::size_t OUTPUT_DEVICE_LEFT = 0;
    static constexpr std::size_t OUTPUT_DEVICE_RIGHT = 1;
    static constexpr std::size_t OUTPUT_DEVICE_VIRTUAL_NFC = 2;
    static constexpr std::size_t OUTPUT_DEVICE_ANDROID = 3;
    static constexpr std::size_t OUTPUT_DEVICE_COUNT = 4;

    using InputDevicePtr = std::unique_ptr<InputDevice>;
    using ButtonDevices = std::array<InputDevicePtr, (size_t)NativeButtonValues::NumButtons>;
    using StickDevices = std::array<InputDevicePtr, (size_t)NativeAnalogValues::NumAnalogs>;
    using ControllerMotionDevices = std::array<InputDevicePtr, (size_t)NativeMotionValues::NumMotions>;
    using TriggerDevices = std::array<InputDevicePtr, (size_t)PadTrigger::NumTriggers>;
    using EmulatedDevices = std::array<InputDevicePtr, MAX_EMULATED_CONTROLLERS>;
    using OutputDevices = std::array<std::unique_ptr<OutputDevice>, OUTPUT_DEVICE_COUNT>;

    using ButtonParams = std::array<Common::ParamPackage, (size_t)NativeButtonValues::NumButtons>;
    using StickParams = std::array<Common::ParamPackage, (size_t)NativeAnalogValues::NumAnalogs>;
    using ControllerMotionParams = std::array<Common::ParamPackage, (size_t)NativeMotionValues::NumMotions>;
    using TriggerParams = std::array<Common::ParamPackage, (size_t)PadTrigger::NumTriggers>;
    using EmulatedParams = std::array<Common::ParamPackage, MAX_EMULATED_CONTROLLERS>;
    using OutputParams = std::array<Common::ParamPackage, OUTPUT_DEVICE_COUNT>;

    struct ControllerMotionInfo
    {
        MotionStatus raw_status{};
        MotionInput emulated{};
    };

    static constexpr InputPowerInfo BATTERY_FULL_POWER_INFO{false, false, static_cast<uint32_t>(SwitchHid_NpadBatteryLevel::Full)};

    struct ControllerStatus
    {
        // Data from the host input devices
        std::array<ButtonStatus, (size_t)NativeButtonValues::NumButtons> button_values{};
        SticksValues stick_values{};
        std::array<ControllerMotionInfo, (size_t)NativeMotionValues::NumMotions> motion_values{};
        std::array<TriggerStatus, (size_t)PadTrigger::NumTriggers> trigger_values{};
        std::array<InputBodyColor, MAX_EMULATED_CONTROLLERS> color_values{};
        std::array<BatteryStatus, MAX_EMULATED_CONTROLLERS> battery_values{};
        CameraStatus camera_values{};
        uint64_t camera_sample{};
        InputNfcStatus nfc_values{.state = InputNfcState::Unknown};

        // Data for the operating system
        SwitchHid_NpadButtonState npad_button_state{};
        SwitchHid_DebugPadButton debug_pad_button_state{};
        bool home{};
        bool capture{};
        InputStick left_stick{};
        InputStick right_stick{};
        int32_t left_trigger{};
        int32_t right_trigger{};
        bool left_trigger_pressed{};
        bool right_trigger_pressed{};
        MotionState motion_state{};
        // Devices that never report a battery read as full, as on the Switch
        std::array<InputPowerInfo, 3> battery_state{BATTERY_FULL_POWER_INFO, BATTERY_FULL_POWER_INFO, BATTERY_FULL_POWER_INFO};
        float ring_force{};
        InputPollingMode left_polling_mode{};
        InputPollingMode right_polling_mode{};
    };

    void LoadDevices();
    void LoadVirtualGamepadParams();
    void ReloadInput();

    void SetButton(const CallbackStatus & callback, std::size_t index, Common::UUID uuid);
    void SetStick(const CallbackStatus & callback, std::size_t index, Common::UUID uuid);
    void SetTrigger(const CallbackStatus & callback, std::size_t index, Common::UUID uuid);
    void SetMotion(const CallbackStatus & callback, std::size_t index);
    void SetColors(const CallbackStatus & callback, std::size_t index);
    void SetBattery(const CallbackStatus & callback, std::size_t index);
    void SetCamera(const CallbackStatus & callback);
    void SetRingAnalog(const CallbackStatus & callback);
    void SetNfc(const CallbackStatus & callback);
    void UpdateMotionState(std::size_t index);

    std::vector<Common::ParamPackage> MappedDevices() const;
    SwitchHid_NpadButton GetTurboButtonMask() const;
    void TriggerOnChange(ControllerTriggerType type);

    const uint32_t m_playerIndex;
    // Virtual devices (amiibo, ring) are only mapped to the first player and handheld
    const bool m_hasVirtualDevices;

    bool m_isInitialized{false};
    f32 m_motionSensitivity{MotionInput::AT_REST_THRESHOLD_STANDARD};
    u32 m_turboButtonState{0};
    std::array<SwitchHid_VibrationValue, 2> m_lastVibrationValue{SWITCHHID_DEFAULT_VIBRATION_VALUE, SWITCHHID_DEFAULT_VIBRATION_VALUE};
    std::array<std::chrono::steady_clock::time_point, 2> m_lastVibrationTimepoint{};

    ButtonParams m_buttonParams;
    StickParams m_stickParams;
    ControllerMotionParams m_motionParams;
    TriggerParams m_triggerParams;
    EmulatedParams m_batteryParams;
    EmulatedParams m_colorParams;
    EmulatedParams m_cameraParams;
    EmulatedParams m_ringParams;
    EmulatedParams m_nfcParams;
    Common::ParamPackage m_androidParams;
    OutputParams m_outputParams;

    ButtonDevices m_buttonDevices;
    StickDevices m_stickDevices;
    ControllerMotionDevices m_motionDevices;
    TriggerDevices m_triggerDevices;
    EmulatedDevices m_batteryDevices;
    EmulatedDevices m_colorDevices;
    EmulatedDevices m_cameraDevices;
    EmulatedDevices m_ringAnalogDevices;
    EmulatedDevices m_nfcDevices;
    OutputDevices m_outputDevices;

    // Virtual gamepad devices
    ButtonParams m_virtualButtonParams;
    StickParams m_virtualStickParams;
    ControllerMotionParams m_virtualMotionParams;
    ButtonDevices m_virtualButtonDevices;
    StickDevices m_virtualStickDevices;
    ControllerMotionDevices m_virtualMotionDevices;

    mutable std::mutex m_mutex;
    mutable std::mutex m_callbackMutex;
    std::vector<std::pair<ControllerEventCallback, void *>> m_callbackList;

    // Stores the current status of all controller input
    ControllerStatus m_controller;
};
