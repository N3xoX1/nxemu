// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "motion_input.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/input.h"
#include "yuzu_common/param_package.h"
#include "yuzu_hid_core/hid_types.h"
#include <nxemu-module-spec/input.h>

namespace InputModule
{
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
    InputDriverResult SetPollingMode(InputDeviceIndex device, InputPollingMode mode) override;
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
    static constexpr std::size_t max_emulated_controllers = 2;
    static constexpr std::size_t output_devices_size = 5;

    using InputDevicePtr = std::unique_ptr<Common::Input::InputDevice>;
    using ButtonDevices = std::array<InputDevicePtr, (size_t)NativeButtonValues::NumButtons>;
    using StickDevices = std::array<InputDevicePtr, (size_t)NativeAnalogValues::NumAnalogs>;
    using ControllerMotionDevices = std::array<InputDevicePtr, (size_t)NativeMotionValues::NumMotions>;
    using TriggerDevices = std::array<InputDevicePtr, (size_t)PadTrigger::NumTriggers>;
    using EmulatedDevices = std::array<InputDevicePtr, max_emulated_controllers>;
    using OutputDevices = std::array<std::unique_ptr<Common::Input::OutputDevice>, output_devices_size>;

    using ButtonParams = std::array<Common::ParamPackage, (size_t)NativeButtonValues::NumButtons>;
    using StickParams = std::array<Common::ParamPackage, (size_t)NativeAnalogValues::NumAnalogs>;
    using ControllerMotionParams = std::array<Common::ParamPackage, (size_t)NativeMotionValues::NumMotions>;
    using TriggerParams = std::array<Common::ParamPackage, (size_t)PadTrigger::NumTriggers>;
    using EmulatedParams = std::array<Common::ParamPackage, max_emulated_controllers>;
    using OutputParams = std::array<Common::ParamPackage, output_devices_size>;

    struct ControllerMotionInfo
    {
        Common::Input::MotionStatus raw_status{};
        MotionInput emulated{};
    };

    static constexpr InputPowerInfo FullPowerInfo{false, false, static_cast<uint32_t>(Core::HID::NpadBatteryLevel::Full)};

    struct ControllerStatus
    {
        // Data from input_common
        std::array<Common::Input::ButtonStatus, (size_t)NativeButtonValues::NumButtons> button_values{};
        SticksValues stick_values{};
        std::array<ControllerMotionInfo, (size_t)NativeMotionValues::NumMotions> motion_values{};
        std::array<Common::Input::TriggerStatus, (size_t)PadTrigger::NumTriggers> trigger_values{};
        std::array<Common::Input::BodyColorStatus, max_emulated_controllers> color_values{};
        std::array<Common::Input::BatteryStatus, max_emulated_controllers> battery_values{};
        Common::Input::CameraStatus camera_values{};
        uint64_t camera_sample{};
        Common::Input::NfcStatus nfc_values{};

        // Data for the operating system
        Core::HID::NpadButtonState npad_button_state{};
        Core::HID::DebugPadButton debug_pad_button_state{};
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
        std::array<InputPowerInfo, 3> battery_state{FullPowerInfo, FullPowerInfo, FullPowerInfo};
        float ring_force{};
        Common::Input::PollingMode left_polling_mode{};
        Common::Input::PollingMode right_polling_mode{};
    };

    void LoadDevices();
    void LoadTASParams();
    void LoadVirtualGamepadParams();
    void ReloadInput();

    void SetButton(const Common::Input::CallbackStatus & callback, std::size_t index, Common::UUID uuid);
    void SetStick(const Common::Input::CallbackStatus & callback, std::size_t index, Common::UUID uuid);
    void SetTrigger(const Common::Input::CallbackStatus & callback, std::size_t index, Common::UUID uuid);
    void SetMotion(const Common::Input::CallbackStatus & callback, std::size_t index);
    void SetColors(const Common::Input::CallbackStatus & callback, std::size_t index);
    void SetBattery(const Common::Input::CallbackStatus & callback, std::size_t index);
    void SetCamera(const Common::Input::CallbackStatus & callback);
    void SetRingAnalog(const Common::Input::CallbackStatus & callback);
    void SetNfc(const Common::Input::CallbackStatus & callback);

    std::vector<Common::ParamPackage> MappedDevices() const;
    Core::HID::NpadButton GetTurboButtonMask() const;
    void TriggerOnChange(ControllerTriggerType type);

    const uint32_t player_index;
    // Virtual devices (camera, amiibo, ring) are only mapped to the first player and handheld
    const bool has_virtual_devices;

    bool is_initialized{false};
    f32 motion_sensitivity{MotionInput::IsAtRestStandard};
    u32 turbo_button_state{0};
    std::array<Core::HID::VibrationValue, 2> last_vibration_value{Core::HID::DEFAULT_VIBRATION_VALUE, Core::HID::DEFAULT_VIBRATION_VALUE};
    std::array<std::chrono::steady_clock::time_point, 2> last_vibration_timepoint{};

    ButtonParams button_params;
    StickParams stick_params;
    ControllerMotionParams motion_params;
    TriggerParams trigger_params;
    EmulatedParams battery_params;
    EmulatedParams color_params;
    EmulatedParams camera_params;
    EmulatedParams ring_params;
    EmulatedParams nfc_params;
    Common::ParamPackage android_params;
    OutputParams output_params;

    ButtonDevices button_devices;
    StickDevices stick_devices;
    ControllerMotionDevices motion_devices;
    TriggerDevices trigger_devices;
    EmulatedDevices battery_devices;
    EmulatedDevices color_devices;
    EmulatedDevices camera_devices;
    EmulatedDevices ring_analog_devices;
    EmulatedDevices nfc_devices;
    OutputDevices output_devices;

    // TAS input devices
    ButtonParams tas_button_params;
    StickParams tas_stick_params;
    ButtonDevices tas_button_devices;
    StickDevices tas_stick_devices;

    // Virtual gamepad devices
    ButtonParams virtual_button_params;
    StickParams virtual_stick_params;
    ControllerMotionParams virtual_motion_params;
    ButtonDevices virtual_button_devices;
    StickDevices virtual_stick_devices;
    ControllerMotionDevices virtual_motion_devices;

    mutable std::mutex mutex;
    mutable std::mutex callback_mutex;
    std::vector<std::pair<ControllerEventCallback, void *>> callback_list;

    // Stores the current status of all controller input
    ControllerStatus controller;
};
} // namespace InputModule
