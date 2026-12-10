#pragma once

#include <array>
#include <cstdint>
#include <nxemu-module-spec/input.h>
#include <string>
#include <vector>

using ButtonsRaw = std::array<std::string, static_cast<size_t>(NativeButtonValues::NumButtons)>;
using AnalogsRaw = std::array<std::string, static_cast<size_t>(NativeAnalogValues::NumAnalogs)>;
using MotionsRaw = std::array<std::string, static_cast<size_t>(NativeMotionValues::NumMotions)>;

// One player: the Switch controller it is configured as and the host input mapped to it
struct InputPlayer
{
    bool connected{};
    ControllerType controller_type{ControllerType::ProController};
    uint32_t body_color_left{};
    uint32_t body_color_right{};
    uint32_t button_color_left{};
    uint32_t button_color_right{};

    ButtonsRaw buttons{};
    AnalogsRaw analogs{};
    MotionsRaw motions{};

    bool vibration_enabled{};
    int32_t vibration_strength{};
    std::string profile_name;

    // Tells platform frontends (e.g. Android) whether to use a device vibrator or the
    // controller's rumble.
    bool use_system_vibrator{};
};

struct TouchFromButtonMap
{
    std::string name;
    std::vector<std::string> buttons;
};

struct InputSettings
{
    std::array<InputPlayer, INPUT_MAX_PLAYERS> players;
    std::string ringcon_analogs;

    bool vibration_enabled;
    bool enable_accurate_vibrations;
    bool global_vibration_enabled;
    bool global_enable_accurate_vibrations;

    bool enable_raw_input;
    bool enable_joycon_driver;
    bool enable_procon_driver;
    std::string udp_input_servers;
    bool enable_udp_controller;
    bool tas_enable;
    bool tas_loop;
    bool mouse_panning;
    // The mouse is reported to games, so it is not used as a touch screen
    bool mouse_enabled;
    uint8_t mouse_panning_x_sensitivity;
    uint8_t mouse_panning_y_sensitivity;
    uint8_t mouse_panning_deadzone_counterweight;
    uint8_t mouse_panning_decay_strength;
    uint8_t mouse_panning_min_decay;
    bool emulate_analog_keyboard;
    std::string touch_device;
    int32_t touch_from_button_map_index;
    std::vector<TouchFromButtonMap> touch_from_button_maps;
};

extern InputSettings inputSettings;

void SetupInputSettings(void);
void CleanupInputSettings(void);
void SaveInputSettings(void);
