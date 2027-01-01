// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "module_common/log.h"

#include "core/core.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/kernel/k_process.h"
#include "core/save_state/archive.h"

template <>
inline constexpr bool Common::IsStatePlain<Service::AM::AppletIdentityInfo> = true;
template <>
inline constexpr bool Common::IsStatePlain<Common::Rectangle<float>> = true;

namespace Service::AM {

Applet::Applet(Core::System& system, std::unique_ptr<Process> process_, bool is_application,
               Kernel::KProcess* lifecycle_process_)
    : context(system, "Applet"), lifecycle_manager(system, context, is_application),
      process(std::move(process_)), lifecycle_process(lifecycle_process_),
      hid_registration(system), gpu_error_detected_event(context),
      friend_invitation_storage_channel_event(context), notification_storage_channel_event(context),
      health_warning_disappeared_system_event(context),
      hdcp_authentication_state_changed_event(context), unknown_event(context),
      acquired_sleep_lock_event(context),
      pop_from_general_channel_event(context), library_applet_launchable_event(context),
      accumulated_suspended_tick_changed_event(context), sleep_lock_event(context) {

    aruid = process->GetProcessId();
    program_id = process->GetProgramId();
    hid_registration.SetAppletResourceUserId(aruid);
    if (lifecycle_process == nullptr) {
        lifecycle_process = process->GetProcess();
    }

    // NXEmu does not emulate the health-warning overlay, so start with its dismissal event signaled.
    health_warning_disappeared_system_event.Signal();
}

Applet::~Applet() = default;

void Applet::SetAppletResourceUserId(AppletResourceUserId new_aruid) {
    aruid = new_aruid;
    hid_registration.SetAppletResourceUserId(aruid);
}

void Applet::SetInteractibleLocked(bool pad_interactible, bool touch_interactible) {
    is_pad_interactible = pad_interactible;
    is_touch_interactible = touch_interactible;

    const bool exit_requested = lifecycle_manager.GetExitRequested();
    hid_registration.EnableAppletToGetInput(pad_interactible && !exit_requested,
                                             touch_interactible && !exit_requested);
}

void Applet::UpdateSuspensionStateLocked(bool force_message) {
    const bool runnable = lifecycle_manager.IsRunnable();
    const bool changed = runnable != is_activity_runnable;

    if ((changed || !is_activity_state_applied) && is_running && lifecycle_process != nullptr) {
        is_activity_state_applied = false;
        const auto activity = runnable ? Kernel::Svc::ProcessActivity::Runnable
                                       : Kernel::Svc::ProcessActivity::Paused;
        if (lifecycle_process->IsSuspended() != !runnable) {
            const auto result = lifecycle_process->SetActivity(activity);
            if (result.IsError()) {
                LOG_WARNING(Service_AM, "Failed to update applet process activity, result={:#x}",
                            result.raw);
            } else {
                is_activity_state_applied = true;
            }
        } else {
            is_activity_state_applied = true;
        }
    }

    if (changed && !runnable) {
        lifecycle_manager.RequestResumeNotification();
    }

    is_activity_runnable = runnable;
    if (lifecycle_manager.UpdateRequestedFocusState() || changed || force_message) {
        lifecycle_manager.SignalSystemEventIfNeeded();
    }
}

void Applet::Serialize(SaveState::Archive& ar) {
    if (!child_applets.empty()) {
        ar.Refuse("The game keeps a window of the console open, such as the keyboard. It may be hidden.");
    }
    if (!context_stack.empty()) {
        ar.Refuse("The game has not read all the data of an applet yet");
    }
    lifecycle_manager.Serialize(ar);
    hid_registration.Serialize(ar);
    display_layer_manager.Serialize(ar);

    ar(is_activity_runnable, is_activity_state_applied, is_pad_interactible, is_touch_interactible,
       window_visible, previous_program_index, previous_screenshot_permission, screen_shot_identity);

    ar(terminate_result, web_in_data, display_logical_width, display_logical_height,
       display_magnification, home_button_double_click_enabled, home_button_short_pressed_blocked,
       overlay_watching_short_home_button, overlay_handling_touch_input,
       home_button_long_pressed_blocked, vr_mode_curtain_required,
       sleep_required_by_high_temperature, sleep_required_by_low_battery,
       cpu_boost_request_priority,
       handling_capture_button_short_pressed_message_enabled_for_applet,
       handling_capture_button_long_pressed_message_enabled_for_applet,
       application_core_usage_mode);

    ar(game_play_recording_supported, game_play_recording_state, media_playback_state,
       jit_service_launched, is_running, application_crash_report_enabled,
       hdcp_authentication_state);

    ar(sleep_lock_enabled, vr_mode_enabled, lcd_backlight_off_enabled, boost_mode,
       request_exit_to_library_applet_at_execute_next_program_enabled,
       user_channel_launch_parameter, preselected_user_launch_parameter);

    ar(exit_locked, fatal_section_count, album_image_orientation, handles_request_to_display,
       screenshot_permission, idle_time_detection_extension, auto_sleep_disabled, suspended_ticks,
       album_image_taken_notification_enabled, record_volume_muted);

    for (Event* event :
         {&gpu_error_detected_event, &friend_invitation_storage_channel_event,
          &notification_storage_channel_event, &health_warning_disappeared_system_event,
          &hdcp_authentication_state_changed_event, &unknown_event, &acquired_sleep_lock_event,
          &pop_from_general_channel_event, &library_applet_launchable_event,
          &accumulated_suspended_tick_changed_event, &sleep_lock_event}) {
        ar.Own(*event);
    }
}

} // namespace Service::AM
