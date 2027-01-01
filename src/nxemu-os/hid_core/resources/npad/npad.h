// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>

#include <cstdint>
#include "hid_core/hid_types.h"
#include "hid_core/resources/abstracted_pad/abstract_pad.h"
#include "hid_core/resources/controller_base.h"
#include "hid_core/resources/npad/npad_resource.h"
#include "hid_core/resources/npad/npad_types.h"
#include "hid_core/resources/npad/npad_vibration.h"
#include "hid_core/resources/vibration/gc_vibration_device.h"
#include "hid_core/resources/vibration/n64_vibration_device.h"
#include "hid_core/resources/vibration/vibration_base.h"
#include "hid_core/resources/vibration/vibration_device.h"

namespace Core::HID {
class EmulatedController;
} // namespace Core::HID

namespace Kernel {
class KEvent;
class KReadableEvent;
} // namespace Kernel

namespace Service::KernelHelpers {
class ServiceContext;
} // namespace Service::KernelHelpers

namespace Service::Set {
class ISystemSettingsServer;
}

union Result;

namespace SaveState {
class Archive;
}

namespace Service::HID {
class AppletResource;
struct HandheldConfig;
struct NpadInternalState;
struct NpadSixAxisSensorLifo;
struct NpadSharedMemoryFormat;

class NPad final {
public:
    explicit NPad(Core::HID::HIDCore& hid_core_, KernelHelpers::ServiceContext& service_context_);
    ~NPad();

    Result Activate();
    Result Activate(uint64_t aruid);

    Result ActivateNpadResource();
    Result ActivateNpadResource(uint64_t aruid);

    void FreeAppletResourceId(uint64_t aruid);

    // When the controller is requesting an update for the shared memory
    void OnUpdate(const Core::Timing::CoreTiming& core_timing);

    Result SetSupportedNpadStyleSet(uint64_t aruid, NpadStyleSet supported_style_set);
    Result GetSupportedNpadStyleSet(uint64_t aruid,
                                    NpadStyleSet& out_supported_style_set) const;
    Result GetMaskedSupportedNpadStyleSet(uint64_t aruid,
                                          NpadStyleSet& out_supported_style_set) const;

    Result SetSupportedNpadIdType(uint64_t aruid,
                                  std::span<const NpadIdType> supported_npad_list);

    Result SetNpadJoyHoldType(uint64_t aruid, NpadJoyHoldType hold_type);
    Result GetNpadJoyHoldType(uint64_t aruid, NpadJoyHoldType& out_hold_type) const;

    Result SetNpadHandheldActivationMode(uint64_t aruid, NpadHandheldActivationMode mode);
    Result GetNpadHandheldActivationMode(uint64_t aruid, NpadHandheldActivationMode& out_mode) const;

    bool SetNpadMode(uint64_t aruid, NpadIdType& new_npad_id, NpadIdType npad_id,
                     NpadJoyDeviceType npad_device_type, NpadJoyAssignmentMode assignment_mode);

    Result AcquireNpadStyleSetUpdateEventHandle(uint64_t aruid, Kernel::KReadableEvent** out_event,
                                                NpadIdType npad_id);

    // Adds a new controller at an index.
    void AddNewControllerAt(uint64_t aruid, NpadStyleIndex controller,
                            NpadIdType npad_id);
    // Adds a new controller at an index with connection status.
    void UpdateControllerAt(uint64_t aruid, NpadStyleIndex controller,
                            NpadIdType npad_id, bool connected);

    Result DisconnectNpad(uint64_t aruid, NpadIdType npad_id);

    Result IsFirmwareUpdateAvailableForSixAxisSensor(
        uint64_t aruid, const Core::HID::SixAxisSensorHandle& sixaxis_handle,
        bool& is_firmware_available) const;
    Result ResetIsSixAxisSensorDeviceNewlyAssigned(
        uint64_t aruid, const Core::HID::SixAxisSensorHandle& sixaxis_handle);

    Result IsUnintendedHomeButtonInputProtectionEnabled(bool& out_is_enabled, uint64_t aruid,
                                                        NpadIdType npad_id) const;
    Result EnableUnintendedHomeButtonInputProtection(uint64_t aruid, NpadIdType npad_id,
                                                     bool is_enabled);

    void SetNpadAnalogStickUseCenterClamp(uint64_t aruid, bool is_enabled);
    void ClearAllConnectedControllers();
    void DisconnectAllConnectedControllers();
    void ConnectAllDisconnectedControllers();
    void ClearAllControllers();

    Result MergeSingleJoyAsDualJoy(uint64_t aruid, NpadIdType npad_id_1,
                                   NpadIdType npad_id_2);
    Result StartLrAssignmentMode(uint64_t aruid);
    Result StopLrAssignmentMode(uint64_t aruid);
    Result SwapNpadAssignment(uint64_t aruid, NpadIdType npad_id_1,
                              NpadIdType npad_id_2);

    // Logical OR for all buttons presses on all controllers
    // Specifically for cheat engine and other features.
    Core::HID::NpadButton GetAndResetPressState();

    Result ApplyNpadSystemCommonPolicy(uint64_t aruid);
    Result ApplyNpadSystemCommonPolicyFull(uint64_t aruid);
    Result ClearNpadSystemCommonPolicy(uint64_t aruid);

    void SetRevision(uint64_t aruid, NpadRevision revision);
    NpadRevision GetRevision(uint64_t aruid);

    Result RegisterAppletResourceUserId(uint64_t aruid);
    void UnregisterAppletResourceUserId(uint64_t aruid);
    void SetNpadExternals(std::shared_ptr<AppletResource> resource,
                          std::recursive_mutex* shared_mutex,
                          std::shared_ptr<HandheldConfig> handheld_config,
                          Kernel::KEvent* input_event, std::mutex* input_mutex,
                          std::shared_ptr<Service::Set::ISystemSettingsServer> settings);

    AppletDetailedUiType GetAppletDetailedUiType(NpadIdType npad_id);

    Result SetNpadCaptureButtonAssignment(uint64_t aruid, NpadStyleSet npad_style_set,
                                          Core::HID::NpadButton button_assignment);
    Result ClearNpadCaptureButtonAssignment(uint64_t aruid);
    std::size_t GetNpadCaptureButtonAssignment(std::span<Core::HID::NpadButton> out_list,
                                               uint64_t aruid) const;

    Result SetNpadSystemExtStateEnabled(uint64_t aruid, bool is_enabled);

    Result AssigningSingleOnSlSrPress(uint64_t aruid, bool is_enabled);

    Result GetLastActiveNpad(NpadIdType& out_npad_id) const;

    NpadVibration* GetVibrationHandler();
    std::vector<NpadVibrationBase*> GetAllVibrationDevices();
    NpadVibrationBase* GetVibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    NpadN64VibrationDevice* GetN64VibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    NpadVibrationDevice* GetNSVibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    NpadGcVibrationDevice* GetGcVibrationDevice(const Core::HID::VibrationDeviceHandle& handle);

    void UpdateHandheldAbstractState();

    void EnableAppletToGetInput(uint64_t aruid);

    void Serialize(SaveState::Archive& ar);

private:
    struct NpadControllerData {
        NpadInternalState* shared_memory = nullptr;
        Core::HID::EmulatedController* device = nullptr;

        bool is_active{};
        bool is_connected{};

        // Dual joycons can have only one side connected
        bool is_dual_left_connected{true};
        bool is_dual_right_connected{true};

        // Current pad state
        NPadGenericState npad_pad_state{};
        NPadGenericState npad_libnx_state{};
        NpadGcTriggerState npad_trigger_state{};
        int callback_key{};
    };

    void ControllerUpdate(ControllerTriggerType type, std::size_t controller_idx);
    void InitNewlyAddedController(uint64_t aruid, NpadIdType npad_id);
    void RequestPadStateUpdate(uint64_t aruid, NpadIdType npad_id);
    void WriteEmptyEntry(NpadInternalState* npad);

    NpadControllerData& GetControllerFromHandle(
        uint64_t aruid, const Core::HID::SixAxisSensorHandle& device_handle);
    const NpadControllerData& GetControllerFromHandle(
        uint64_t aruid, const Core::HID::SixAxisSensorHandle& device_handle) const;
    NpadControllerData& GetControllerFromNpadIdType(uint64_t aruid, NpadIdType npad_id);
    const NpadControllerData& GetControllerFromNpadIdType(uint64_t aruid,
                                                          NpadIdType npad_id) const;

    Core::HID::SixAxisSensorProperties& GetSixaxisProperties(
        uint64_t aruid, const Core::HID::SixAxisSensorHandle& device_handle);
    const Core::HID::SixAxisSensorProperties& GetSixaxisProperties(
        uint64_t aruid, const Core::HID::SixAxisSensorHandle& device_handle) const;

    Core::HID::HIDCore& hid_core;
    KernelHelpers::ServiceContext& service_context;

    int32_t ref_counter{};
    mutable std::mutex mutex;
    NPadResource npad_resource;
    AppletResourceHolder applet_resource_holder{};
    std::array<AbstractPad, MaxSupportedNpadIdTypes> abstracted_pads;
    NpadVibration vibration_handler{};

    std::atomic<uint64_t> press_state{};
    bool callbacks_registered{};
    std::array<std::array<NpadControllerData, MaxSupportedNpadIdTypes>, AruidIndexMax>
        controller_data{};
};
} // namespace Service::HID
