// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "yuzu_common/common_funcs.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/input.h"
#include "yuzu_hid_core/hid_types.h"
#include "yuzu_hid_core/irsensor/irs_types.h"
#include <nxemu-module-spec/input.h>
#include <nxemu-module-spec/operating_system.h>

namespace Core::HID {

struct AnalogSticks {
    AnalogStickState left{};
    AnalogStickState right{};
};

// Buttons, sticks and triggers read together from one sample of the input module
struct NpadInputState {
    NpadButtonState buttons{};
    AnalogSticks sticks{};
    NpadGcTriggerState triggers{};
};

struct ControllerColors {
    NpadControllerColor fullkey{};
    NpadControllerColor left{};
    NpadControllerColor right{};
};

struct BatteryLevelState {
    NpadPowerInfo dual{};
    NpadPowerInfo left{};
    NpadPowerInfo right{};
};

struct CameraState {
    Core::IrSensor::ImageTransferProcessorFormat format{};
    std::vector<u8> data{};
    std::size_t sample{};
};

struct RingSensorForce {
    f32 force;
};

using NfcState = Common::Input::NfcStatus;

enum EmulatedDeviceIndex : u8 {
    LeftIndex,
    RightIndex,
    DualIndex,
    AllDevices,
};

struct ControllerUpdateCallback {
    std::function<void(ControllerTriggerType)> on_change;
    bool is_npad_service;
};

// The Switch side of an emulated controller. The host input comes from the input module.
class EmulatedController : public IEmulatedController {
public:
    /**
     * @param npad_id_type npad id type for this specific controller
     * @param input the input module controller that holds the mapped host devices
     */
    EmulatedController(NpadIdType npad_id_type_, IInputController& input_);
    ~EmulatedController();

    YUZU_NON_COPYABLE(EmulatedController);
    YUZU_NON_MOVEABLE(EmulatedController);

    /// Converts the controller type from settings to npad type
    static NpadStyleIndex MapSettingsTypeToNPad(ControllerType type);

    /// Converts npad type to the equivalent of controller type from settings
    static ControllerType MapNPadToSettingsType(NpadStyleIndex type);

    /// Gets the NpadIdType for this controller
    NpadIdType GetNpadIdType() const;

    /// Sets the NpadStyleIndex for this controller
    void SetNpadStyleIndex(NpadStyleIndex npad_type_) override;

    /// Gets the NpadStyleIndex for this controller
    NpadStyleIndex GetNpadStyleIndex() const override;

    /// Sets the supported controller types. Disconnects the controller if current type is not supported
    void SetSupportedNpadStyleTag(NpadStyleTag supported_styles);

    /// Sets the connected status to true
    void Connect() override;

    /// Sets the connected status to false
    void Disconnect() override;

    /// Returns true if the controller has the connected status
    bool IsConnected() const override;

    /// Applies the controller type, connected state and colors from the input settings
    void ApplySettings();

    /// Reloads the mapping from the input settings, then applies the player settings
    void ReloadFromSettings() override;

    /// Stores the controller type, connected state and mapping in the input settings
    void SaveCurrentConfig() override;

    /// Returns the latest status of button input for the hid::HomeButton service
    HomeButtonState GetHomeButtons() const;

    /// Returns the latest status of button input for the hid::CaptureButton service
    CaptureButtonState GetCaptureButtons() const;

    /// Returns the latest status of button input for the hid::Npad service
    NpadButtonState GetNpadButtons() const;

    /// Returns the buttons, sticks and triggers for the hid::Npad service from one read
    NpadInputState GetNpadInput() const;

    /// Returns the latest status of button input for the debug pad service
    DebugPadButton GetDebugPadButtons() const;

    /// Returns the latest status of stick input from the mouse
    AnalogSticks GetSticks() const;

    /// Returns the latest status of trigger input from the mouse
    NpadGcTriggerState GetTriggers() const;

    /// Returns the latest status of motion input from the mouse
    MotionState GetMotions() const;

    /// Returns the latest color value from the controller
    ControllerColors GetColors() const;

    /// Returns the latest battery status from the controller
    BatteryLevelState GetBattery() const;

    /// Returns the latest camera status from the controller
    const CameraState& GetCamera() const;

    /// Returns the latest ringcon force sensor value
    RingSensorForce GetRingSensorForce() const;

    /// Returns the latest ntag status from the controller
    const NfcState& GetNfc() const;

    /// Sends an on/off vibration to the left device
    bool SetVibration(bool should_vibrate);

    /// Sends a GC vibration to the left device
    bool SetVibration(u32 slot, Core::HID::VibrationGcErmCommand erm_command);

    /// Sends a specific vibration to the output device
    bool SetVibration(DeviceIndex device_index, const VibrationValue& vibration);

    /// Gets the last vibration value sent to the output device
    VibrationValue GetActualVibrationValue(DeviceIndex device_index) const;

    /// Returns true if the output device supports vibration
    bool IsVibrationEnabled(std::size_t device_index);

    /// Sets the desired data to be polled from a controller
    Common::Input::DriverResult SetPollingMode(EmulatedDeviceIndex device_index,
                                               Common::Input::PollingMode polling_mode);

    /// Gets the current polling mode from a controller
    Common::Input::PollingMode GetPollingMode(EmulatedDeviceIndex device_index) const;

    /// Sets the desired camera format to be polled from a controller
    bool SetCameraFormat(Core::IrSensor::ImageTransferProcessorFormat camera_format);

    /// Returns true if the device has nfc support
    bool HasNfc() const;

    /// Sets the joycon in nfc mode and increments the handle count
    bool AddNfcHandle();

    /// Decrements the handle count if zero sets the joycon in active mode
    bool RemoveNfcHandle();

    /// Start searching for nfc tags
    bool StartNfcPolling();

    /// Stop searching for nfc tags
    bool StopNfcPolling();

    /// Returns true if the nfc tag was readable
    bool ReadAmiiboData(std::vector<u8>& data);

    /// Returns true if the nfc tag was written
    bool WriteNfc(const std::vector<u8>& data);

    /// Returns true if the nfc tag was readable
    bool ReadMifareData(const Common::Input::MifareRequest& request,
                        Common::Input::MifareRequest& out_data);

    /// Returns true if the nfc tag was written
    bool WriteMifareData(const Common::Input::MifareRequest& request);

    /// Returns the led pattern corresponding to this emulated controller
    LedPattern GetLedPattern() const;

    /// Asks the output device to change the player led pattern
    void SetLedPattern();

    /// Changes sensitivity of the motion sensor
    void SetGyroscopeZeroDriftMode(GyroscopeZeroDriftMode mode);

    /**
     * Adds a callback to the list of events
     * @param update_callback A ConsoleUpdateCallback that will be triggered
     * @return an unique key corresponding to the callback index in the list
     */
    int SetCallback(ControllerUpdateCallback update_callback);

    /**
     * Removes a callback from the list stopping any future events to this object
     * @param key Key corresponding to the callback index in the list
     */
    void DeleteCallback(int key);

    /// Swaps the state of the turbo buttons and updates motion input
    void StatusUpdate();

private:
    static void CALL OnInputEvent(ControllerTriggerType type, void* user);

    /// Returns true if the current controller is a fullkey style controller
    bool IsControllerFullkey() const;

    /// Checks the current controller type against the supported_style_tag
    bool IsControllerSupported() const;

    /// Reads the host input state from the input module
    InputControllerState InputState() const;

    NpadButtonState ToNpadButtons(const InputControllerState& state) const;
    static AnalogSticks ToSticks(const InputControllerState& state);
    NpadGcTriggerState ToTriggers(const InputControllerState& state) const;

    /// Handles an event from the input module
    void HandleInputEvent(ControllerTriggerType type);

    /**
     * Triggers a callback that something has changed on the controller status
     * @param type Input type of the event to trigger
     * @param is_service_update indicates if this event should only be sent to HID services
     */
    void TriggerOnChange(ControllerTriggerType type, bool is_service_update);

    IInputController& input;
    const NpadIdType npad_id_type;
    NpadStyleIndex npad_type{NpadStyleIndex::None};
    NpadStyleIndex original_npad_type{NpadStyleIndex::None};
    NpadStyleTag supported_style_tag{NpadStyleSet::All};
    bool is_connected{false};
    std::size_t nfc_handles{0};
    std::array<VibrationValue, 2> last_vibration_value{DEFAULT_VIBRATION_VALUE,
                                                       DEFAULT_VIBRATION_VALUE};
    Common::Input::PollingMode left_polling_mode{};
    Common::Input::PollingMode right_polling_mode{};

    // Colors from settings, the devices may report their own
    ControllerColors settings_colors{};

    // Last values read from the input module, returned by reference
    mutable CameraState camera_state{};
    mutable NfcState nfc_state{};

    mutable std::mutex mutex;
    mutable std::mutex callback_mutex;
    mutable std::mutex npad_mutex;
    mutable std::mutex connect_mutex;
    mutable std::mutex camera_mutex;
    std::unordered_map<int, ControllerUpdateCallback> callback_list;
    int last_callback_key = 0;
};

} // namespace Core::HID
