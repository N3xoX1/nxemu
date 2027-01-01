// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <mutex>
#include <span>

#include <cstdint>
#include "core/hle/result.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/hid_types.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad_data.h"
#include "hid_core/resources/npad/npad_types.h"

namespace Core {
class System;
}

namespace Kernel {
class KReadableEvent;
}

namespace SaveState {
class Archive;
}

namespace Service::HID {
struct DataStatusFlag;

struct NpadControllerState {
    bool is_styleset_update_event_initialized{};
    INSERT_PADDING_BYTES(0x7);
    Kernel::KEvent* style_set_update_event{nullptr};
    INSERT_PADDING_BYTES(0x27);
};

struct NpadState {
    DataStatusFlag flag{};
    uint64_t aruid{};
    NPadData data{};
    std::array<std::array<Core::HID::NpadButton, StyleIndexCount>, MaxSupportedNpadIdTypes>
        button_config;
    std::array<NpadControllerState, MaxSupportedNpadIdTypes> controller_state;
    NpadRevision npad_revision;
};

/// Handles Npad request from HID interfaces
class NPadResource final {
public:
    explicit NPadResource(KernelHelpers::ServiceContext& context);
    ~NPadResource();

    NPadData* GetActiveData();
    uint64_t GetActiveDataAruid();

    Result RegisterAppletResourceUserId(uint64_t aruid);
    void UnregisterAppletResourceUserId(uint64_t aruid);

    void FreeAppletResourceId(uint64_t aruid);

    Result Activate(uint64_t aruid);
    Result Activate();
    Result Deactivate();

    void SetAppletResourceUserId(uint64_t aruid);
    std::size_t GetIndexFromAruid(uint64_t aruid) const;

    Result ApplyNpadSystemCommonPolicy(uint64_t aruid, bool is_full_policy);
    Result ClearNpadSystemCommonPolicy(uint64_t aruid);

    Result SetSupportedNpadStyleSet(uint64_t aruid, NpadStyleSet style_set);
    Result GetSupportedNpadStyleSet(NpadStyleSet& out_style_Set, uint64_t aruid) const;
    Result GetMaskedSupportedNpadStyleSet(NpadStyleSet& out_style_set, uint64_t aruid) const;
    Result GetAvailableStyleset(NpadStyleSet& out_style_set, uint64_t aruid) const;

    NpadRevision GetNpadRevision(uint64_t aruid) const;
    void SetNpadRevision(uint64_t aruid, NpadRevision revision);

    Result IsSupportedNpadStyleSet(bool& is_set, uint64_t aruid);

    Result SetNpadJoyHoldType(uint64_t aruid, NpadJoyHoldType hold_type);
    Result GetNpadJoyHoldType(NpadJoyHoldType& hold_type, uint64_t aruid) const;

    Result SetNpadHandheldActivationMode(uint64_t aruid, NpadHandheldActivationMode activation_mode);
    Result GetNpadHandheldActivationMode(NpadHandheldActivationMode& activation_mode,
                                         uint64_t aruid) const;

    Result SetSupportedNpadIdType(uint64_t aruid,
                                  std::span<const NpadIdType> supported_npad_list);
    bool IsControllerSupported(uint64_t aruid, NpadStyleIndex style_index) const;

    Result SetLrAssignmentMode(uint64_t aruid, bool is_enabled);
    Result GetLrAssignmentMode(bool& is_enabled, uint64_t aruid) const;

    Result SetAssigningSingleOnSlSrPress(uint64_t aruid, bool is_enabled);
    Result IsAssigningSingleOnSlSrPressEnabled(bool& is_enabled, uint64_t aruid) const;

    Result AcquireNpadStyleSetUpdateEventHandle(uint64_t aruid, Kernel::KReadableEvent** out_event,
                                                NpadIdType npad_id);
    Result SignalStyleSetUpdateEvent(uint64_t aruid, NpadIdType npad_id);

    Result GetHomeProtectionEnabled(bool& is_enabled, uint64_t aruid,
                                    NpadIdType npad_id) const;
    Result SetHomeProtectionEnabled(uint64_t aruid, NpadIdType npad_id, bool is_enabled);

    Result SetNpadAnalogStickUseCenterClamp(uint64_t aruid, bool is_enabled);

    Result SetButtonConfig(uint64_t aruid, NpadIdType npad_id, std::size_t index,
                           Core::HID::NpadButton button_config);
    Core::HID::NpadButton GetButtonConfig(uint64_t aruid, NpadIdType npad_id,
                                          std::size_t index, Core::HID::NpadButton mask,
                                          bool is_enabled);
    void ResetButtonConfig();

    Result SetNpadCaptureButtonAssignment(uint64_t aruid, NpadStyleSet npad_style_set,
                                          Core::HID::NpadButton button_assignment);
    Result ClearNpadCaptureButtonAssignment(uint64_t aruid);
    std::size_t GetNpadCaptureButtonAssignment(std::span<Core::HID::NpadButton> out_list,
                                               uint64_t aruid) const;

    Result SetNpadSystemExtStateEnabled(uint64_t aruid, bool is_enabled);

    void Serialize(SaveState::Archive& ar);

private:
    NPadData active_data{};
    AruidRegisterList registration_list{};
    std::array<NpadState, AruidIndexMax> state{};
    uint64_t active_data_aruid{};
    NpadJoyHoldType default_hold_type{};
    int32_t ref_counter{};

    KernelHelpers::ServiceContext& service_context;
};
} // namespace Service::HID
