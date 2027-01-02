#pragma once

#include "player_input.h"
#include "os_types.h"
#include <nxemu-module-spec/operating_system.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct OSSettings
{
    // Applet
    AppletMode cabinet_applet_mode;
    AppletMode controller_applet_mode;
    AppletMode data_erase_applet_mode;
    AppletMode error_applet_mode;
    AppletMode net_connect_applet_mode;
    AppletMode player_select_applet_mode;
    AppletMode swkbd_applet_mode;
    AppletMode mii_edit_applet_mode;
    AppletMode web_applet_mode;
    AppletMode shop_applet_mode;
    AppletMode photo_viewer_applet_mode;
    AppletMode offline_web_applet_mode;
    AppletMode login_share_applet_mode;
    AppletMode wifi_web_auth_applet_mode;
    AppletMode my_page_applet_mode;

    // Audio
    AudioMode global_sound_index;

    // System
    Language language_index;
    int32_t region_setting;
    int32_t global_region_setting;
    TimeZone time_zone_index;
    MemoryLayout memory_layout_mode;
    MemoryLayout global_memory_layout_mode;
    bool custom_rtc_enabled;
    int64_t custom_rtc;
    int64_t custom_rtc_offset;
    bool rng_seed_enabled;
    uint32_t rng_seed;
    bool input_movie_fixed_clock;
    std::string device_name;
    int32_t current_user;
    DockedMode use_docked_mode;
    DockedMode global_docked_mode;
    bool use_multi_core;
    bool global_use_multi_core;
    bool cpu_hle_synchronization;
    bool global_cpu_hle_synchronization;
    bool native_zstd;
    bool global_native_zstd;
    bool use_speed_limit;
    bool uncapped_present;
    uint16_t speed_limit;
    uint16_t global_speed_limit;
    uint32_t host_counter_frequency;

    // Video
    bool use_reactive_flushing;
    std::atomic<bool> background_gpu_readbacks;
    /// global_sound_index == Surround, for the audio output monitor thread
    std::atomic<bool> surround_allowed;
    bool use_video_framerate;
    std::atomic<int32_t> input_lag_mode; // InputLagMode
    std::atomic<bool> patches_wait_for_gpu_fences;

    // Network
    /// Hides the host connection from the guest (nifm, DNS, sockets). On by default: games stay
    /// offline. Stored by the setting table; services read the live copy below.
    bool airplane_mode_setting;
    /// Live copy of airplane_mode_setting, read by service threads while the UI toggles it.
    std::atomic<bool> airplane_mode;

    // Linux
    bool enable_gamemode;

    // Controls: the input module owns the players and their mapping
    bool motion_enabled;
    // Off: the mouse is not reported to games
    bool mouse_enabled;
    bool keyboard_enabled;
    bool global_keyboard_enabled;
    bool debug_pad_enabled;
    TouchscreenInput touchscreen;
    bool enable_ring_controller;
    bool random_amiibo_id;
};

extern OSSettings osSettings;

void SetupOsSetting(void);
void CleanupOsSetting(void);
void SaveOsSettings(void);
Region ConsoleRegion();
