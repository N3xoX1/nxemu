// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// What a save state keeps of the controllers: what the game asked for, and the memory that it reads them
// from. Which controllers are connected is up to the player, who may have others when the state is loaded.

#include <algorithm>
#include <mutex>

#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "core/save_state/archive.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/resource_manager.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/controller_base.h"
#include "hid_core/resources/debug_pad/debug_pad.h"
#include "hid_core/resources/digitizer/digitizer.h"
#include "hid_core/resources/keyboard/keyboard.h"
#include "hid_core/resources/mouse/debug_mouse.h"
#include "hid_core/resources/mouse/mouse.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/palma/palma.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/six_axis/console_six_axis.h"
#include "hid_core/resources/six_axis/seven_six_axis.h"
#include "hid_core/resources/six_axis/six_axis.h"
#include "hid_core/resources/system_buttons/capture_button.h"
#include "hid_core/resources/system_buttons/home_button.h"
#include "hid_core/resources/system_buttons/sleep_button.h"
#include "hid_core/resources/touch_screen/touch_screen_resource.h"
#include "hid_core/resources/unique_pad/unique_pad.h"

template <>
inline constexpr bool Common::IsStatePlain<Service::HID::HandheldConfig> = true;
template <>
inline constexpr bool Common::IsStatePlain<Service::HID::TouchAruidData> = true;
template <>
inline constexpr bool Common::IsStatePlain<Service::HID::AutoPilotState> = true;
template <>
inline constexpr bool Common::IsStatePlain<Service::HID::GestureState> = true;
template <>
inline constexpr bool Common::IsStatePlain<Common::Point<float>> = true;
template <>
inline constexpr bool Common::IsStatePlain<Core::HID::SixAxisSensorFusionParameters> = true;

namespace Service::HID
{

void ResourceManager::Serialize(SaveState::Archive & ar)
{
    std::scoped_lock lock{shared_mutex};
    applet_resource->Serialize(ar);
    ar(*handheld_config);
    for (ControllerBase * const controller : std::initializer_list<ControllerBase *>{
             capture_button.get(), console_six_axis.get(), debug_mouse.get(), debug_pad.get(), digitizer.get(), home_button.get(),
             keyboard.get(), mouse.get(), sleep_button.get(), unique_pad.get()})
    {
        controller->SerializeActivation(ar);
    }
    npad->Serialize(ar);
    palma->Serialize(ar);
    six_axis->Serialize(ar);
    seven_six_axis->Serialize(ar);
    touch_resource->Serialize(ar);
}

void AppletResource::Serialize(SaveState::Archive & ar)
{
    ar(active_aruid, registration_list.flag, registration_list.aruid, ref_counter, active_vibration_aruid);
    for (std::size_t i = 0; i < AruidIndexMax; ++i)
    {
        SharedMemoryHolder & memory = shared_memory_holder[i];
        bool is_mapped = memory.IsMapped();
        ar(data[i].flag.raw, data[i].aruid, is_mapped);
        if (memory.IsMapped() && !is_mapped)
        {
            memory.Finalize();
        }
        else if (!memory.IsMapped() && is_mapped && memory.Initialize(system).IsError())
        {
            throw Common::StateError("The system has no memory left for the controllers");
        }
        data[i].shared_memory_format = memory.GetAddress();
        if (is_mapped)
        {
            ar.Own(*memory.GetHandle());
            ar.Bytes(memory.GetAddress(), sizeof(SharedMemoryFormat));
        }
    }
}

void ControllerBase::SerializeActivation(SaveState::Archive & ar)
{
    bool is_wanted = is_activated;
    ar(is_wanted);
    if (is_wanted)
    {
        Activate();
    }
    else
    {
        DeactivateController();
    }
}

void NPadData::Serialize(SaveState::Archive & ar)
{
    ar(status.raw, supported_npad_style_set, npad_hold_type, handheld_activation_mode, supported_npad_id_types);
    ar(npad_button_assignment, supported_npad_id_types_count, is_unintended_home_button_input_protection);
}

void NPadResource::Serialize(SaveState::Archive & ar)
{
    ar(registration_list.flag, registration_list.aruid, active_data_aruid, default_hold_type, ref_counter);
    active_data.Serialize(ar);
    for (NpadState & npad : state)
    {
        ar(npad.flag.raw, npad.aruid, npad.button_config, npad.npad_revision);
        npad.data.Serialize(ar);
        for (NpadControllerState & controller : npad.controller_state)
        {
            bool has_event = controller.is_styleset_update_event_initialized;
            ar(has_event);
            if (has_event && !controller.is_styleset_update_event_initialized)
            {
                controller.style_set_update_event = service_context.CreateEvent("NpadResource:StylesetUpdateEvent");
            }
            else if (!has_event && controller.is_styleset_update_event_initialized)
            {
                service_context.CloseEvent(controller.style_set_update_event);
            }
            controller.is_styleset_update_event_initialized = has_event;
            if (has_event)
            {
                ar.Own(*controller.style_set_update_event);
            }
        }
    }
}

void NpadVibration::Serialize(SaveState::Archive & ar)
{
    std::scoped_lock lock{mutex};
    ar(session_aruid);
}

void NPad::Serialize(SaveState::Archive & ar)
{
    ar(ref_counter);
    npad_resource.Serialize(ar);
    vibration_handler.Serialize(ar);
    for (std::size_t i = 0; i < AruidIndexMax; ++i)
    {
        const AruidData & applet = *applet_resource_holder.applet_resource->GetAruidDataByIndex(i);
        for (std::size_t j = 0; j < MaxSupportedNpadIdTypes; ++j)
        {
            NpadControllerData & controller = controller_data[i][j];
            const NpadStyleIndex style = controller.device->GetNpadStyleIndex();
            const bool is_connected = controller.device->IsConnected();
            NpadStyleIndex saved_style = style;
            ar(controller.is_active, controller.is_connected, controller.is_dual_left_connected, controller.is_dual_right_connected, saved_style);
            if (ar.IsSaving())
            {
                continue;
            }
            controller.shared_memory = applet.flag.is_assigned ? &applet.shared_memory_format->npad.npad_entry[j].internal_state : nullptr;
            if (controller.shared_memory && (controller.is_connected != is_connected || (is_connected && style != saved_style)))
            {
                // The game learns about it as if the player had changed the controller now.
                const NpadIdType npad_id = controller.device->GetNpadIdType();
                DisconnectNpad(applet.aruid, npad_id);
                UpdateControllerAt(applet.aruid, style, npad_id, is_connected);
            }
        }
    }
}

void Palma::Serialize(SaveState::Archive & ar)
{
    SerializeActivation(ar);
    ar(is_connectable, database_id_version, operation.operation, operation.result, operation.data, fr_mode, active_handle.npad_id);
    ar.Own(*operation_complete_event);
}

void SixAxis::Serialize(SaveState::Archive & ar)
{
    SerializeActivation(ar);
    for (NpadControllerData & controller : controller_data)
    {
        ar(controller.sixaxis_sensor_enabled);
        for (SixaxisParameters * const parameters : {&controller.sixaxis_fullkey, &controller.sixaxis_handheld, &controller.sixaxis_dual_left, &controller.sixaxis_dual_right, &controller.sixaxis_left, &controller.sixaxis_right, &controller.sixaxis_unknown})
        {
            ar(parameters->is_fusion_enabled, parameters->unaltered_passthrough, parameters->fusion, parameters->gyroscope_zero_drift_mode);
        }
    }
}

void SevenSixAxis::Serialize(SaveState::Archive & ar)
{
    std::scoped_lock lock{transfer_memory_mutex};
    SerializeActivation(ar);
    std::uint64_t address = transfer_memory.GetValue();
    ar(address, transfer_memory_aruid, last_saved_timestamp, last_global_timestamp);
    transfer_memory = address;
    ar.Bytes(&seven_sixaxis_lifo, sizeof(seven_sixaxis_lifo));
}

void GestureHandler::Serialize(SaveState::Archive & ar)
{
    std::int64_t sampling_number = last_gesture_state.sampling_number;
    std::int64_t detection_count = last_gesture.detection_count;
    ar(sampling_number, detection_count);
    if (ar.IsLoading())
    {
        // A gesture lasts from one time to another, and the time jumps. The numbers go on: a game reads the gestures again until they follow each other.
        *this = {};
        last_gesture_state.sampling_number = sampling_number;
        last_gesture.detection_count = detection_count;
    }
}

void TouchResource::Serialize(SaveState::Archive & ar)
{
    std::int32_t users = global_ref_counter;
    std::int32_t gesture_users = gesture_ref_counter;
    std::int32_t touch_users = touch_ref_counter;
    ar(users, gesture_users, touch_users);
    if (ar.IsLoading())
    {
        if (users != 0 && global_ref_counter == 0 && ActivateTouch().IsError())
        {
            throw Common::StateError("The touch screen does not start");
        }
        // The sensor goes on once it runs.
        global_ref_counter = std::max(users, std::min(global_ref_counter, 1));
        gesture_ref_counter = gesture_users;
        touch_ref_counter = touch_users;
    }
    gesture_handler.Serialize(ar);
    ar(gesture_state, sample_number, is_auto_pilot_initialized, auto_pilot, aruid_data, magnification, offset, default_touch_screen_mode);
}

} // namespace Service::HID
