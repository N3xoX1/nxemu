#pragma once

#include "player_input.h"
#include "os_types.h"
#include <nxemu-module-spec/operating_system.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <yuzu_audio_core/audio_types.h>
#include <yuzu_common/common_types.h>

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
    AudioCore::Sink::AudioEngine sink_id;
    std::string audio_output_device_id;
    std::string audio_input_device_id;
    AudioMode global_sound_index;
    u8 volume;
    bool audio_muted;
    bool dump_audio_commands;

    // System
    Language language_index;
    s32 region_setting;
    s32 global_region_setting;
    TimeZone time_zone_index;
    MemoryLayout memory_layout_mode;
    MemoryLayout global_memory_layout_mode;
    bool custom_rtc_enabled;
    s64 custom_rtc;
    s64 custom_rtc_offset;
    bool rng_seed_enabled;
    u32 rng_seed;
    std::string device_name;
    s32 current_user;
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
    u16 speed_limit;
    u16 global_speed_limit;

    // Video
    bool use_reactive_flushing;
    std::atomic<bool> background_gpu_readbacks;
    /// global_sound_index == Surround, for the audio output monitor thread
    std::atomic<bool> surround_allowed;
    bool use_video_framerate;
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
