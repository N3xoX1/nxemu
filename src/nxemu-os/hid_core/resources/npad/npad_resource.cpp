// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "hid_core/hid_result.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/npad/npad_resource.h"
#include "hid_core/resources/npad/npad_types.h"

namespace Service::HID {

NPadResource::NPadResource(KernelHelpers::ServiceContext& context) : service_context{context} {}

NPadResource::~NPadResource() = default;

Result NPadResource::RegisterAppletResourceUserId(uint64_t aruid) {
    const auto aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index < AruidIndexMax) {
        return ResultAruidAlreadyRegistered;
    }

    std::size_t data_index = AruidIndexMax;
    for (std::size_t i = 0; i < AruidIndexMax; i++) {
        if (!state[i].flag.is_initialized) {
            data_index = i;
            break;
        }
    }

    if (data_index == AruidIndexMax) {
        return ResultAruidNoAvailableEntries;
    }

    auto& aruid_data = state[data_index];

    aruid_data.aruid = aruid;
    aruid_data.flag.is_initialized.Assign(true);

    data_index = AruidIndexMax;
    for (std::size_t i = 0; i < AruidIndexMax; i++) {
        if (registration_list.flag[i] == RegistrationStatus::Initialized) {
            if (registration_list.aruid[i] != aruid) {
                continue;
            }
            data_index = i;
            break;
        }
        // TODO: Don't Handle pending delete here
        if (registration_list.flag[i] == RegistrationStatus::None ||
            registration_list.flag[i] == RegistrationStatus::PendingDelete) {
            data_index = i;
            break;
        }
    }

    if (data_index == AruidIndexMax) {
        return ResultSuccess;
    }

    registration_list.flag[data_index] = RegistrationStatus::Initialized;
    registration_list.aruid[data_index] = aruid;

    return ResultSuccess;
}

void NPadResource::UnregisterAppletResourceUserId(uint64_t aruid) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);

    FreeAppletResourceId(aruid);
    if (aruid_index < AruidIndexMax) {
        state[aruid_index] = {};
        registration_list.flag[aruid_index] = RegistrationStatus::PendingDelete;
    }

    for (std::size_t i = 0; i < AruidIndexMax; i++) {
        if (registration_list.flag[i] == RegistrationStatus::Initialized) {
            active_data_aruid = registration_list.aruid[i];
        }
    }
}

void NPadResource::FreeAppletResourceId(uint64_t aruid) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);

    if (aruid_index >= AruidIndexMax) {
        return;
    }

    auto& aruid_data = state[aruid_index];

    aruid_data.flag.is_assigned.Assign(false);

    for (auto& controller_state : aruid_data.controller_state) {
        if (!controller_state.is_styleset_update_event_initialized) {
            continue;
        }
        service_context.CloseEvent(controller_state.style_set_update_event);
        controller_state.is_styleset_update_event_initialized = false;
    }
}

Result NPadResource::Activate(uint64_t aruid) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);

    if (aruid_index >= AruidIndexMax) {
        return ResultSuccess;
    }

    auto& state_data = state[aruid_index];

    if (state_data.flag.is_assigned) {
        return ResultAruidAlreadyRegistered;
    }

    state_data.flag.is_assigned.Assign(true);
    state_data.data.ClearNpadSystemCommonPolicy();
    state_data.npad_revision = NpadRevision::Revision0;
    state_data.button_config = {};

    if (active_data_aruid == aruid) {
        default_hold_type = active_data.GetNpadJoyHoldType();
        active_data.SetNpadJoyHoldType(default_hold_type);
    }
    return ResultSuccess;
}

Result NPadResource::Activate() {
    if (ref_counter == std::numeric_limits<int32_t>::max() - 1) {
        return ResultAppletResourceOverflow;
    }
    if (ref_counter == 0) {
        RegisterAppletResourceUserId(SystemAruid);
        Activate(SystemAruid);
    }
    ref_counter++;
    return ResultSuccess;
}

Result NPadResource::Deactivate() {
    if (ref_counter == 0) {
        return ResultAppletResourceNotInitialized;
    }

    UnregisterAppletResourceUserId(SystemAruid);
    ref_counter--;
    return ResultSuccess;
}

NPadData* NPadResource::GetActiveData() {
    return &active_data;
}

uint64_t NPadResource::GetActiveDataAruid() {
    return active_data_aruid;
}

void NPadResource::SetAppletResourceUserId(uint64_t aruid) {
    if (active_data_aruid == aruid) {
        return;
    }

    active_data_aruid = aruid;
    default_hold_type = active_data.GetNpadJoyHoldType();
    const uint64_t aruid_index = GetIndexFromAruid(aruid);

    if (aruid_index >= AruidIndexMax) {
        return;
    }

    auto& data = state[aruid_index].data;
    if (data.GetNpadStatus().is_policy || data.GetNpadStatus().is_full_policy) {
        data.SetNpadJoyHoldType(default_hold_type);
    }

    active_data = data;
    if (data.GetNpadStatus().is_hold_type_set) {
        active_data.SetNpadJoyHoldType(default_hold_type);
    }
}

std::size_t NPadResource::GetIndexFromAruid(uint64_t aruid) const {
    for (std::size_t i = 0; i < AruidIndexMax; i++) {
        if (registration_list.flag[i] == RegistrationStatus::Initialized &&
            registration_list.aruid[i] == aruid) {
            return i;
        }
    }
    return AruidIndexMax;
}

Result NPadResource::ApplyNpadSystemCommonPolicy(uint64_t aruid, bool is_full_policy) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& data = state[aruid_index].data;
    data.SetNpadSystemCommonPolicy(is_full_policy);
    data.SetNpadJoyHoldType(default_hold_type);
    if (active_data_aruid == aruid) {
        active_data.SetNpadSystemCommonPolicy(is_full_policy);
        active_data.SetNpadJoyHoldType(default_hold_type);
    }
    return ResultSuccess;
}

Result NPadResource::ClearNpadSystemCommonPolicy(uint64_t aruid) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.ClearNpadSystemCommonPolicy();
    if (active_data_aruid == aruid) {
        active_data.ClearNpadSystemCommonPolicy();
    }
    return ResultSuccess;
}

Result NPadResource::SetSupportedNpadStyleSet(uint64_t aruid, NpadStyleSet style_set) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& data = state[aruid_index].data;
    data.SetSupportedNpadStyleSet(style_set);
    if (active_data_aruid == aruid) {
        active_data.SetSupportedNpadStyleSet(style_set);
        active_data.SetNpadJoyHoldType(data.GetNpadJoyHoldType());
    }
    return ResultSuccess;
}

Result NPadResource::GetSupportedNpadStyleSet(NpadStyleSet& out_style_Set,
                                              uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& data = state[aruid_index].data;
    if (!data.GetNpadStatus().is_supported_styleset_set) {
        return ResultUndefinedStyleset;
    }

    out_style_Set = data.GetSupportedNpadStyleSet();
    return ResultSuccess;
}

Result NPadResource::GetMaskedSupportedNpadStyleSet(NpadStyleSet& out_style_set,
                                                    uint64_t aruid) const {
    if (aruid == SystemAruid) {
        out_style_set = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
                        (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
                        (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Palma |
                        (uint32_t)NpadStyleSet::SystemExt | (uint32_t)NpadStyleSet::System);
        return ResultSuccess;
    }

    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& data = state[aruid_index].data;
    if (!data.GetNpadStatus().is_supported_styleset_set) {
        return ResultUndefinedStyleset;
    }

    NpadStyleSet mask{NpadStyleSet::None};
    out_style_set = data.GetSupportedNpadStyleSet();

    switch (state[aruid_index].npad_revision) {
    case NpadRevision::Revision1:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Gc |
               (uint32_t)NpadStyleSet::Palma | (uint32_t)NpadStyleSet::SystemExt |
               (uint32_t)NpadStyleSet::System);
        break;
    case NpadRevision::Revision2:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Gc |
               (uint32_t)NpadStyleSet::Palma | (uint32_t)NpadStyleSet::Lark |
               (uint32_t)NpadStyleSet::SystemExt | (uint32_t)NpadStyleSet::System);
        break;
    case NpadRevision::Revision3:
    case NpadRevision::Revision5:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Gc |
               (uint32_t)NpadStyleSet::Palma | (uint32_t)NpadStyleSet::Lark |
               (uint32_t)NpadStyleSet::HandheldLark | (uint32_t)NpadStyleSet::Lucia |
               (uint32_t)NpadStyleSet::Lagoon | (uint32_t)NpadStyleSet::Lager |
               (uint32_t)NpadStyleSet::SystemExt | (uint32_t)NpadStyleSet::System);
        break;
    default:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::SystemExt |
               (uint32_t)NpadStyleSet::System);
        break;
    }

    out_style_set = (NpadStyleSet)((uint32_t)out_style_set & (uint32_t)mask);
    return ResultSuccess;
}

Result NPadResource::GetAvailableStyleset(NpadStyleSet& out_style_set, uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& data = state[aruid_index].data;
    if (!data.GetNpadStatus().is_supported_styleset_set) {
        return ResultUndefinedStyleset;
    }

    NpadStyleSet mask{NpadStyleSet::None};
    out_style_set = data.GetSupportedNpadStyleSet();

    switch (state[aruid_index].npad_revision) {
    case NpadRevision::Revision1:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Gc |
               (uint32_t)NpadStyleSet::Palma | (uint32_t)NpadStyleSet::SystemExt |
               (uint32_t)NpadStyleSet::System);
        break;
    case NpadRevision::Revision2:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Gc |
               (uint32_t)NpadStyleSet::Palma | (uint32_t)NpadStyleSet::Lark |
               (uint32_t)NpadStyleSet::SystemExt | (uint32_t)NpadStyleSet::System);
        break;
    case NpadRevision::Revision3:
    case NpadRevision::Revision5:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::Gc |
               (uint32_t)NpadStyleSet::Palma | (uint32_t)NpadStyleSet::Lark |
               (uint32_t)NpadStyleSet::HandheldLark | (uint32_t)NpadStyleSet::Lucia |
               (uint32_t)NpadStyleSet::Lagoon | (uint32_t)NpadStyleSet::Lager |
               (uint32_t)NpadStyleSet::SystemExt | (uint32_t)NpadStyleSet::System);
        break;
    default:
        mask = (NpadStyleSet)((uint32_t)NpadStyleSet::Fullkey | (uint32_t)NpadStyleSet::Handheld |
               (uint32_t)NpadStyleSet::JoyDual | (uint32_t)NpadStyleSet::JoyLeft |
               (uint32_t)NpadStyleSet::JoyRight | (uint32_t)NpadStyleSet::SystemExt |
               (uint32_t)NpadStyleSet::System);
        break;
    }

    out_style_set = (NpadStyleSet)((uint32_t)out_style_set & (uint32_t)mask);
    return ResultSuccess;
}

NpadRevision NPadResource::GetNpadRevision(uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return NpadRevision::Revision0;
    }

    return state[aruid_index].npad_revision;
}

Result NPadResource::IsSupportedNpadStyleSet(bool& is_set, uint64_t aruid) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    is_set = state[aruid_index].data.GetNpadStatus().is_supported_styleset_set.Value() != 0;
    return ResultSuccess;
}

Result NPadResource::SetNpadJoyHoldType(uint64_t aruid, NpadJoyHoldType hold_type) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetNpadJoyHoldType(hold_type);
    if (active_data_aruid == aruid) {
        active_data.SetNpadJoyHoldType(hold_type);
    }
    return ResultSuccess;
}

Result NPadResource::GetNpadJoyHoldType(NpadJoyHoldType& hold_type, uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& data = state[aruid_index].data;
    if (data.GetNpadStatus().is_policy || data.GetNpadStatus().is_full_policy) {
        hold_type = active_data.GetNpadJoyHoldType();
        return ResultSuccess;
    }
    hold_type = data.GetNpadJoyHoldType();
    return ResultSuccess;
}

Result NPadResource::SetNpadHandheldActivationMode(uint64_t aruid,
                                                   NpadHandheldActivationMode activation_mode) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetHandheldActivationMode(activation_mode);
    if (active_data_aruid == aruid) {
        active_data.SetHandheldActivationMode(activation_mode);
    }
    return ResultSuccess;
}

Result NPadResource::GetNpadHandheldActivationMode(NpadHandheldActivationMode& activation_mode,
                                                   uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    activation_mode = state[aruid_index].data.GetHandheldActivationMode();
    return ResultSuccess;
}

Result NPadResource::SetSupportedNpadIdType(
    uint64_t aruid, std::span<const NpadIdType> supported_npad_list) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }
    if (supported_npad_list.size() > MaxSupportedNpadIdTypes) {
        return ResultInvalidArraySize;
    }

    Result result = state[aruid_index].data.SetSupportedNpadIdType(supported_npad_list);
    if (result.IsSuccess() && active_data_aruid == aruid) {
        result = active_data.SetSupportedNpadIdType(supported_npad_list);
    }

    return result;
}

bool NPadResource::IsControllerSupported(uint64_t aruid, NpadStyleIndex style_index) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return false;
    }
    return state[aruid_index].data.IsNpadStyleIndexSupported(style_index);
}

Result NPadResource::SetLrAssignmentMode(uint64_t aruid, bool is_enabled) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetLrAssignmentMode(is_enabled);
    if (active_data_aruid == aruid) {
        active_data.SetLrAssignmentMode(is_enabled);
    }
    return ResultSuccess;
}

Result NPadResource::GetLrAssignmentMode(bool& is_enabled, uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    is_enabled = state[aruid_index].data.GetLrAssignmentMode();
    return ResultSuccess;
}

Result NPadResource::SetAssigningSingleOnSlSrPress(uint64_t aruid, bool is_enabled) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetAssigningSingleOnSlSrPress(is_enabled);
    if (active_data_aruid == aruid) {
        active_data.SetAssigningSingleOnSlSrPress(is_enabled);
    }
    return ResultSuccess;
}

Result NPadResource::IsAssigningSingleOnSlSrPressEnabled(bool& is_enabled, uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    is_enabled = state[aruid_index].data.GetAssigningSingleOnSlSrPress();
    return ResultSuccess;
}

Result NPadResource::AcquireNpadStyleSetUpdateEventHandle(uint64_t aruid,
                                                          Kernel::KReadableEvent** out_event,
                                                          NpadIdType npad_id) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    auto& controller_state = state[aruid_index].controller_state[NpadIdTypeToIndex(npad_id)];
    if (!controller_state.is_styleset_update_event_initialized) {
        // Auto clear = true
        controller_state.style_set_update_event =
            service_context.CreateEvent("NpadResource:StylesetUpdateEvent");

        // Assume creating the event succeeds otherwise crash the system here
        controller_state.is_styleset_update_event_initialized = true;
    }

    *out_event = &controller_state.style_set_update_event->GetReadableEvent();

    if (controller_state.is_styleset_update_event_initialized) {
        controller_state.style_set_update_event->Signal();
    }

    return ResultSuccess;
}

Result NPadResource::SignalStyleSetUpdateEvent(uint64_t aruid, NpadIdType npad_id) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }
    auto controller = state[aruid_index].controller_state[NpadIdTypeToIndex(npad_id)];
    if (controller.is_styleset_update_event_initialized) {
        controller.style_set_update_event->Signal();
    }
    return ResultSuccess;
}

Result NPadResource::GetHomeProtectionEnabled(bool& is_enabled, uint64_t aruid,
                                              NpadIdType npad_id) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    is_enabled = state[aruid_index].data.GetHomeProtectionEnabled(npad_id);
    return ResultSuccess;
}

Result NPadResource::SetHomeProtectionEnabled(uint64_t aruid, NpadIdType npad_id,
                                              bool is_enabled) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetHomeProtectionEnabled(is_enabled, npad_id);
    if (active_data_aruid == aruid) {
        active_data.SetHomeProtectionEnabled(is_enabled, npad_id);
    }
    return ResultSuccess;
}

Result NPadResource::SetNpadAnalogStickUseCenterClamp(uint64_t aruid, bool is_enabled) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetNpadAnalogStickUseCenterClamp(is_enabled);
    if (active_data_aruid == aruid) {
        active_data.SetNpadAnalogStickUseCenterClamp(is_enabled);
    }
    return ResultSuccess;
}

Result NPadResource::SetButtonConfig(uint64_t aruid, NpadIdType npad_id, std::size_t index,
                                     Core::HID::NpadButton button_config) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].button_config[NpadIdTypeToIndex(npad_id)][index] = button_config;
    return ResultSuccess;
}

Core::HID::NpadButton NPadResource::GetButtonConfig(uint64_t aruid, NpadIdType npad_id,
                                                    std::size_t index, Core::HID::NpadButton mask,
                                                    bool is_enabled) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return Core::HID::NpadButton::None;
    }

    auto& button_config = state[aruid_index].button_config[NpadIdTypeToIndex(npad_id)][index];
    if (is_enabled) {
        button_config = button_config | mask;
        return button_config;
    }

    button_config = Core::HID::NpadButton::None;
    return Core::HID::NpadButton::None;
}

void NPadResource::ResetButtonConfig() {
    for (auto& selected_state : state) {
        selected_state.button_config = {};
    }
}

Result NPadResource::SetNpadCaptureButtonAssignment(uint64_t aruid,
                                                    NpadStyleSet npad_style_set,
                                                    Core::HID::NpadButton button_assignment) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    // Must be a power of two
    const uint32_t raw_styleset = static_cast<uint32_t>(npad_style_set);
    if (raw_styleset == 0 && (raw_styleset & (raw_styleset - 1)) != 0) {
        return ResultMultipleStyleSetSelected;
    }

    std::size_t style_index{};
    NpadStyleSet style_selected{};
    for (style_index = 0; style_index < StyleIndexCount; ++style_index) {
        style_selected = GetStylesetByIndex(style_index);
        if (npad_style_set == style_selected) {
            break;
        }
    }

    if (style_selected == NpadStyleSet::None) {
        return ResultMultipleStyleSetSelected;
    }

    state[aruid_index].data.SetCaptureButtonAssignment(button_assignment, style_index);
    if (active_data_aruid == aruid) {
        active_data.SetCaptureButtonAssignment(button_assignment, style_index);
    }
    return ResultSuccess;
}

Result NPadResource::ClearNpadCaptureButtonAssignment(uint64_t aruid) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    for (std::size_t i = 0; i < StyleIndexCount; i++) {
        state[aruid_index].data.SetCaptureButtonAssignment(Core::HID::NpadButton::None, i);
        if (active_data_aruid == aruid) {
            active_data.SetCaptureButtonAssignment(Core::HID::NpadButton::None, i);
        }
    }
    return ResultSuccess;
}

std::size_t NPadResource::GetNpadCaptureButtonAssignment(std::span<Core::HID::NpadButton> out_list,
                                                         uint64_t aruid) const {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return 0;
    }
    return state[aruid_index].data.GetNpadCaptureButtonAssignmentList(out_list);
}

void NPadResource::SetNpadRevision(uint64_t aruid, NpadRevision revision) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return;
    }

    state[aruid_index].npad_revision = revision;
}

Result NPadResource::SetNpadSystemExtStateEnabled(uint64_t aruid, bool is_enabled) {
    const uint64_t aruid_index = GetIndexFromAruid(aruid);
    if (aruid_index >= AruidIndexMax) {
        return ResultNpadNotConnected;
    }

    state[aruid_index].data.SetNpadAnalogStickUseCenterClamp(is_enabled);
    if (active_data_aruid == aruid) {
        active_data.SetNpadAnalogStickUseCenterClamp(is_enabled);
    }
    return ResultSuccess;
}

} // namespace Service::HID
