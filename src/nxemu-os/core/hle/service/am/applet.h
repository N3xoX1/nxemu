// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <list>
#include <mutex>
#include <stack>
#include "common/math_util.h"
#include "core/hle/service/apm/apm_controller.h"
#include "core/hle/service/caps/caps_types.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/os/event.h"
#include "core/hle/service/service.h"

#include "core/hle/service/am/am_types.h"
#include "core/hle/service/am/lifecycle_manager.h"
#include "core/hle/service/am/display_layer_manager.h"
#include "core/hle/service/am/hid_registration.h"
#include "core/hle/service/am/process.h"

namespace SaveState {
class Archive;
}

namespace Service::AM {

class IStorage;

struct Applet {
    explicit Applet(Core::System& system, std::unique_ptr<Process> process_, bool is_application,
                    Kernel::KProcess* lifecycle_process_ = nullptr);
    ~Applet();

    // Lock
    std::mutex lock{};

    // Event creation helper
    KernelHelpers::ServiceContext context;

    LifecycleManager lifecycle_manager;

    // Process
    std::unique_ptr<Process> process;
    Kernel::KProcess* lifecycle_process{};
    bool is_activity_runnable{true};
    bool is_activity_state_applied{};
    bool is_pad_interactible{true};
    bool is_touch_interactible{true};
    bool window_visible{true};

    // Creation state
    AppletId applet_id{};
    AppletResourceUserId aruid{};
    AppletProcessLaunchReason launch_reason{};
    AppletType type{};
    ProgramId program_id{};
    LibraryAppletMode library_applet_mode{};
    int32_t program_index{};
    int32_t previous_program_index{-1};
    ScreenshotPermission previous_screenshot_permission{ScreenshotPermission::Enable};

    // TODO: some fields above can be AppletIdentityInfo
    AppletIdentityInfo screen_shot_identity;

    // hid state
    HidRegistration hid_registration;

    // vi state
    DisplayLayerManager display_layer_manager{};

    // Applet common functions
    Result terminate_result{};
    // Common and web arguments pushed to a guest web applet, kept to answer the caller if
    // the applet ends without returning a result.
    std::vector<std::vector<uint8_t>> web_in_data{};
    int32_t display_logical_width{};
    int32_t display_logical_height{};
    Common::Rectangle<float> display_magnification{0, 0, 1, 1};
    bool home_button_double_click_enabled{};
    bool home_button_short_pressed_blocked{};
    bool overlay_watching_short_home_button{};
    bool overlay_handling_touch_input{};
    bool home_button_long_pressed_blocked{};
    bool vr_mode_curtain_required{};
    bool sleep_required_by_high_temperature{};
    bool sleep_required_by_low_battery{};
    int32_t cpu_boost_request_priority{-1};
    bool handling_capture_button_short_pressed_message_enabled_for_applet{};
    bool handling_capture_button_long_pressed_message_enabled_for_applet{};
    uint32_t application_core_usage_mode{};

    // Application functions
    bool game_play_recording_supported{};
    GamePlayRecordingState game_play_recording_state{GamePlayRecordingState::Disabled};
    bool media_playback_state{};
    bool jit_service_launched{};
    bool is_running{};
    bool application_crash_report_enabled{};
    int32_t hdcp_authentication_state{};

    // Common state
    bool sleep_lock_enabled{};
    bool vr_mode_enabled{};
    bool lcd_backlight_off_enabled{};
    APM::CpuBoostMode boost_mode{};
    bool request_exit_to_library_applet_at_execute_next_program_enabled{};

    // Channels
    std::deque<std::vector<uint8_t>> user_channel_launch_parameter{};
    std::deque<std::vector<uint8_t>> preselected_user_launch_parameter{};
    std::stack<std::shared_ptr<IStorage>> context_stack{};

    // Caller applet
    std::weak_ptr<Applet> caller_applet{};
    std::shared_ptr<AppletDataBroker> caller_applet_broker{};
    std::list<std::shared_ptr<Applet>> child_applets{};

    // Self state
    bool exit_locked{};
    int32_t fatal_section_count{};
    Capture::AlbumImageOrientation album_image_orientation{};
    bool handles_request_to_display{};
    ScreenshotPermission screenshot_permission{};
    IdleTimeDetectionExtension idle_time_detection_extension{};
    bool auto_sleep_disabled{};
    uint64_t suspended_ticks{};
    bool album_image_taken_notification_enabled{};
    bool record_volume_muted{};

    // Events
    Event gpu_error_detected_event;
    Event friend_invitation_storage_channel_event;
    Event notification_storage_channel_event;
    Event health_warning_disappeared_system_event;
    Event hdcp_authentication_state_changed_event;
    Event unknown_event;
    Event acquired_sleep_lock_event;
    Event pop_from_general_channel_event;
    Event library_applet_launchable_event;
    Event accumulated_suspended_tick_changed_event;
    Event sleep_lock_event;

    // Frontend state
    std::shared_ptr<Frontend::FrontendApplet> frontend{};

    void UpdateSuspensionStateLocked(bool force_message);
    void SetInteractibleLocked(bool pad_interactible, bool touch_interactible);
    void SetAppletResourceUserId(AppletResourceUserId new_aruid);

    void Serialize(SaveState::Archive& ar);
};

} // namespace Service::AM
