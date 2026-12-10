#include "input_settings.h"
#include "input_settings_identifiers.h"
#include <string_view>
#include <common/json_util.h>
#include <nxemu-core/settings/module_setting_table.h>
#include <nxemu-module-spec/base.h>

extern IModuleSettings * g_settings;

InputSettings inputSettings{};

namespace
{
constexpr const char * SettingsSection = "nxemu-input";

enum class SettingType
{
    Boolean,
    IntValue,
    UIntValue,
    String,
    ControllerTypeValue,
};

const char * ControllerTypeToString(ControllerType value)
{
    switch (value)
    {
    case ControllerType::ProController: return "ProController";
    case ControllerType::DualJoyconDetached: return "DualJoyconDetached";
    case ControllerType::LeftJoycon: return "LeftJoycon";
    case ControllerType::RightJoycon: return "RightJoycon";
    case ControllerType::Handheld: return "Handheld";
    case ControllerType::GameCube: return "GameCube";
    case ControllerType::Pokeball: return "Pokeball";
    case ControllerType::NES: return "NES";
    case ControllerType::SNES: return "SNES";
    case ControllerType::N64: return "N64";
    case ControllerType::SegaGenesis: return "SegaGenesis";
    }
    return "ProController";
}

ControllerType ControllerTypeFromString(std::string_view str)
{
    if (str == "DualJoyconDetached") return ControllerType::DualJoyconDetached;
    if (str == "LeftJoycon") return ControllerType::LeftJoycon;
    if (str == "RightJoycon") return ControllerType::RightJoycon;
    if (str == "Handheld") return ControllerType::Handheld;
    if (str == "GameCube") return ControllerType::GameCube;
    if (str == "Pokeball") return ControllerType::Pokeball;
    if (str == "NES") return ControllerType::NES;
    if (str == "SNES") return ControllerType::SNES;
    if (str == "N64") return ControllerType::N64;
    if (str == "SegaGenesis") return ControllerType::SegaGenesis;
    return ControllerType::ProController;
}

class InputSetting
{
public:
    InputSetting(const char * id, const char * path, bool * val, bool defaultValue);
    InputSetting(const char * id, const char * path, int32_t * val, int32_t defaultValue);
    InputSetting(const char * id, const char * path, uint32_t * val, uint32_t defaultValue);
    InputSetting(const char * id, const char * path, std::string * val, const char * defaultValue);
    InputSetting(const char * id, const char * path, ControllerType * val, ControllerType defaultValue);
    InputSetting(const char * id, const char * path, bool * val, const char * fallbackId);

    const char * identifier;
    const char * json_path;
    SettingType settingType;
    bool debugSetting{false};
    const char * fallback{nullptr};
    bool gameValue{false};
    union
    {
        bool boolValue;
        int32_t intValue;
        uint32_t uintValue;
        const char * stringValue;
        ControllerType controllerType;
    } defaults;
    union
    {
        bool * boolValue;
        int32_t * intValue;
        uint32_t * uintValue;
        std::string * stringValue;
        ControllerType * controllerType;
    } value;
};

InputSetting settings[] = {
        { nullptr, "controller\\player_0\\Button\\A", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::A], "engine:keyboard,code:67,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\B", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::B], "engine:keyboard,code:88,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\X", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::X], "engine:keyboard,code:86,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\Y", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::Y], "engine:keyboard,code:90,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\LStick", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::LStick], "engine:keyboard,code:70,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\RStick", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::RStick], "engine:keyboard,code:71,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\L", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::L], "engine:keyboard,code:81,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\R", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::R], "engine:keyboard,code:69,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\ZL", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::ZL], "engine:keyboard,code:82,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\ZR", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::ZR], "engine:keyboard,code:84,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\Plus", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::Plus], "engine:keyboard,code:77,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\Minus", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::Minus], "engine:keyboard,code:78,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\DLeft", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::DLeft], "engine:keyboard,code:37,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\DUp", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::DUp], "engine:keyboard,code:38,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\DRight", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::DRight], "engine:keyboard,code:39,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\DDown", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::DDown], "engine:keyboard,code:40,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\SLLeft", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::SLLeft], "engine:keyboard,code:81,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\SRLeft", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::SRLeft], "engine:keyboard,code:69,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\Home", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::Home], "engine:keyboard,code:0,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\Screenshot", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::Screenshot], "engine:keyboard,code:0,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\SLRight", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::SLRight], "engine:keyboard,code:81,toggle:0" },
        { nullptr, "controller\\player_0\\Button\\SRRight", &inputSettings.players[0].buttons[(size_t)NativeButtonValues::SRRight], "engine:keyboard,code:69,toggle:0" },
        { nullptr, "controller\\player_0\\Analog\\LStick", &inputSettings.players[0].analogs[(size_t)NativeAnalogValues::LStick], "engine:analog_from_button,up:engine$0keyboard$1code$087$1toggle$00,left:engine$0keyboard$1code$065$1toggle$00,modifier:engine$0keyboard$1code$016$1toggle$00,down:engine$0keyboard$1code$083$1toggle$00,right:engine$0keyboard$1code$068$1toggle$00" },
        { nullptr, "controller\\player_0\\Analog\\RStick", &inputSettings.players[0].analogs[(size_t)NativeAnalogValues::RStick], "engine:analog_from_button,up:engine$0keyboard$1code$073$1toggle$00,left:engine$0keyboard$1code$074$1toggle$00,modifier:engine$0keyboard$1code$00$1toggle$00,down:engine$0keyboard$1code$075$1toggle$00,right:engine$0keyboard$1code$076$1toggle$00" },
        { nullptr, "controller\\player_0\\Motion\\Left", &inputSettings.players[0].motions[(size_t)NativeMotionValues::MotionLeft], "engine:keyboard,code:55,toggle:0" },
        { nullptr, "controller\\player_0\\Motion\\Right", &inputSettings.players[0].motions[(size_t)NativeMotionValues::MotionRight], "engine:keyboard,code:56,toggle:0" },
        { NXInputSetting::Player0VibrationEnabled, "controller\\player_0\\Vibration\\Enabled", &inputSettings.players[0].vibration_enabled, true },
        { NXInputSetting::Player0VibrationStrength, "controller\\player_0\\Vibration\\Strength", &inputSettings.players[0].vibration_strength, 100 },
        { nullptr, "controller\\player_0\\ProfileName", &inputSettings.players[0].profile_name, "" },
        { nullptr, "controller\\player_0\\Vibration\\UseSystem", &inputSettings.players[0].use_system_vibrator, false },
        { nullptr, "controller\\player_0\\Connected", &inputSettings.players[0].connected, true },
        { nullptr, "controller\\player_0\\ControllerType", &inputSettings.players[0].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_0\\BodyColor\\Left", &inputSettings.players[0].body_color_left, 0u },
        { nullptr, "controller\\player_0\\BodyColor\\Right", &inputSettings.players[0].body_color_right, 0u },
        { nullptr, "controller\\player_0\\ButtonColor\\Left", &inputSettings.players[0].button_color_left, 0u },
        { nullptr, "controller\\player_0\\ButtonColor\\Right", &inputSettings.players[0].button_color_right, 0u },

        { nullptr, "controller\\player_1\\Button\\A", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::A], "" },
        { nullptr, "controller\\player_1\\Button\\B", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::B], "" },
        { nullptr, "controller\\player_1\\Button\\X", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::X], "" },
        { nullptr, "controller\\player_1\\Button\\Y", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::Y], "" },
        { nullptr, "controller\\player_1\\Button\\LStick", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::LStick], "" },
        { nullptr, "controller\\player_1\\Button\\RStick", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::RStick], "" },
        { nullptr, "controller\\player_1\\Button\\L", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::L], "" },
        { nullptr, "controller\\player_1\\Button\\R", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::R], "" },
        { nullptr, "controller\\player_1\\Button\\ZL", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::ZL], "" },
        { nullptr, "controller\\player_1\\Button\\ZR", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::ZR], "" },
        { nullptr, "controller\\player_1\\Button\\Plus", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::Plus], "" },
        { nullptr, "controller\\player_1\\Button\\Minus", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::Minus], "" },
        { nullptr, "controller\\player_1\\Button\\DLeft", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::DLeft], "" },
        { nullptr, "controller\\player_1\\Button\\DUp", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::DUp], "" },
        { nullptr, "controller\\player_1\\Button\\DRight", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::DRight], "" },
        { nullptr, "controller\\player_1\\Button\\DDown", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::DDown], "" },
        { nullptr, "controller\\player_1\\Button\\SLLeft", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::SLLeft], "" },
        { nullptr, "controller\\player_1\\Button\\SRLeft", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::SRLeft], "" },
        { nullptr, "controller\\player_1\\Button\\Home", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::Home], "" },
        { nullptr, "controller\\player_1\\Button\\Screenshot", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::Screenshot], "" },
        { nullptr, "controller\\player_1\\Button\\SLRight", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::SLRight], "" },
        { nullptr, "controller\\player_1\\Button\\SRRight", &inputSettings.players[1].buttons[(size_t)NativeButtonValues::SRRight], "" },
        { nullptr, "controller\\player_1\\Analog\\LStick", &inputSettings.players[1].analogs[(size_t)NativeAnalogValues::LStick], "" },
        { nullptr, "controller\\player_1\\Analog\\RStick", &inputSettings.players[1].analogs[(size_t)NativeAnalogValues::RStick], "" },
        { nullptr, "controller\\player_1\\Motion\\Left", &inputSettings.players[1].motions[(size_t)NativeMotionValues::MotionLeft], "" },
        { nullptr, "controller\\player_1\\Motion\\Right", &inputSettings.players[1].motions[(size_t)NativeMotionValues::MotionRight], "" },
        { NXInputSetting::Player1VibrationEnabled, "controller\\player_1\\Vibration\\Enabled", &inputSettings.players[1].vibration_enabled, true },
        { NXInputSetting::Player1VibrationStrength, "controller\\player_1\\Vibration\\Strength", &inputSettings.players[1].vibration_strength, 100 },
        { nullptr, "controller\\player_1\\ProfileName", &inputSettings.players[1].profile_name, "" },
        { nullptr, "controller\\player_1\\Vibration\\UseSystem", &inputSettings.players[1].use_system_vibrator, false },
        { nullptr, "controller\\player_1\\Connected", &inputSettings.players[1].connected, false },
        { nullptr, "controller\\player_1\\ControllerType", &inputSettings.players[1].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_1\\BodyColor\\Left", &inputSettings.players[1].body_color_left, 0u },
        { nullptr, "controller\\player_1\\BodyColor\\Right", &inputSettings.players[1].body_color_right, 0u },
        { nullptr, "controller\\player_1\\ButtonColor\\Left", &inputSettings.players[1].button_color_left, 0u },
        { nullptr, "controller\\player_1\\ButtonColor\\Right", &inputSettings.players[1].button_color_right, 0u },

        {nullptr, "controller\\player_2\\Button\\A", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_2\\Button\\B", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_2\\Button\\X", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_2\\Button\\Y", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_2\\Button\\LStick", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_2\\Button\\RStick", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_2\\Button\\L", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_2\\Button\\R", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_2\\Button\\ZL", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_2\\Button\\ZR", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_2\\Button\\Plus", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_2\\Button\\Minus", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_2\\Button\\DLeft", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_2\\Button\\DUp", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_2\\Button\\DRight", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_2\\Button\\DDown", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_2\\Button\\SLLeft", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_2\\Button\\SRLeft", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_2\\Button\\Home", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_2\\Button\\Screenshot", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_2\\Button\\SLRight", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_2\\Button\\SRRight", &inputSettings.players[2].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_2\\Analog\\LStick", &inputSettings.players[2].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_2\\Analog\\RStick", &inputSettings.players[2].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_2\\Motion\\Left", &inputSettings.players[2].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_2\\Motion\\Right", &inputSettings.players[2].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {NXInputSetting::Player2VibrationEnabled, "controller\\player_2\\Vibration\\Enabled", &inputSettings.players[2].vibration_enabled, true},
        {NXInputSetting::Player2VibrationStrength, "controller\\player_2\\Vibration\\Strength", &inputSettings.players[2].vibration_strength, 100},
        {nullptr, "controller\\player_2\\ProfileName", &inputSettings.players[2].profile_name, ""},
        {nullptr, "controller\\player_2\\Vibration\\UseSystem", &inputSettings.players[2].use_system_vibrator, false},
        { nullptr, "controller\\player_2\\Connected", &inputSettings.players[2].connected, false },
        { nullptr, "controller\\player_2\\ControllerType", &inputSettings.players[2].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_2\\BodyColor\\Left", &inputSettings.players[2].body_color_left, 0u },
        { nullptr, "controller\\player_2\\BodyColor\\Right", &inputSettings.players[2].body_color_right, 0u },
        { nullptr, "controller\\player_2\\ButtonColor\\Left", &inputSettings.players[2].button_color_left, 0u },
        { nullptr, "controller\\player_2\\ButtonColor\\Right", &inputSettings.players[2].button_color_right, 0u },

        {nullptr, "controller\\player_3\\Button\\A", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_3\\Button\\B", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_3\\Button\\X", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_3\\Button\\Y", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_3\\Button\\LStick", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_3\\Button\\RStick", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_3\\Button\\L", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_3\\Button\\R", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_3\\Button\\ZL", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_3\\Button\\ZR", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_3\\Button\\Plus", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_3\\Button\\Minus", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_3\\Button\\DLeft", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_3\\Button\\DUp", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_3\\Button\\DRight", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_3\\Button\\DDown", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_3\\Button\\SLLeft", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_3\\Button\\SRLeft", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_3\\Button\\Home", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_3\\Button\\Screenshot", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_3\\Button\\SLRight", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_3\\Button\\SRRight", &inputSettings.players[3].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_3\\Analog\\LStick", &inputSettings.players[3].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_3\\Analog\\RStick", &inputSettings.players[3].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_3\\Motion\\Left", &inputSettings.players[3].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_3\\Motion\\Right", &inputSettings.players[3].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {NXInputSetting::Player3VibrationEnabled, "controller\\player_3\\Vibration\\Enabled", &inputSettings.players[3].vibration_enabled, true},
        {NXInputSetting::Player3VibrationStrength, "controller\\player_3\\Vibration\\Strength", &inputSettings.players[3].vibration_strength, 100},
        {nullptr, "controller\\player_3\\ProfileName", &inputSettings.players[3].profile_name, ""},
        {nullptr, "controller\\player_3\\Vibration\\UseSystem", &inputSettings.players[3].use_system_vibrator, false},
        { nullptr, "controller\\player_3\\Connected", &inputSettings.players[3].connected, false },
        { nullptr, "controller\\player_3\\ControllerType", &inputSettings.players[3].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_3\\BodyColor\\Left", &inputSettings.players[3].body_color_left, 0u },
        { nullptr, "controller\\player_3\\BodyColor\\Right", &inputSettings.players[3].body_color_right, 0u },
        { nullptr, "controller\\player_3\\ButtonColor\\Left", &inputSettings.players[3].button_color_left, 0u },
        { nullptr, "controller\\player_3\\ButtonColor\\Right", &inputSettings.players[3].button_color_right, 0u },

        {nullptr, "controller\\player_4\\Button\\A", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_4\\Button\\B", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_4\\Button\\X", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_4\\Button\\Y", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_4\\Button\\LStick", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_4\\Button\\RStick", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_4\\Button\\L", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_4\\Button\\R", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_4\\Button\\ZL", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_4\\Button\\ZR", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_4\\Button\\Plus", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_4\\Button\\Minus", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_4\\Button\\DLeft", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_4\\Button\\DUp", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_4\\Button\\DRight", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_4\\Button\\DDown", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_4\\Button\\SLLeft", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_4\\Button\\SRLeft", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_4\\Button\\Home", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_4\\Button\\Screenshot", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_4\\Button\\SLRight", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_4\\Button\\SRRight", &inputSettings.players[4].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_4\\Analog\\LStick", &inputSettings.players[4].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_4\\Analog\\RStick", &inputSettings.players[4].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_4\\Motion\\Left", &inputSettings.players[4].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_4\\Motion\\Right", &inputSettings.players[4].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {NXInputSetting::Player4VibrationEnabled, "controller\\player_4\\Vibration\\Enabled", &inputSettings.players[4].vibration_enabled, true},
        {NXInputSetting::Player4VibrationStrength, "controller\\player_4\\Vibration\\Strength", &inputSettings.players[4].vibration_strength, 100},
        {nullptr, "controller\\player_4\\ProfileName", &inputSettings.players[4].profile_name, ""},
        {nullptr, "controller\\player_4\\Vibration\\UseSystem", &inputSettings.players[4].use_system_vibrator, false},
        { nullptr, "controller\\player_4\\Connected", &inputSettings.players[4].connected, false },
        { nullptr, "controller\\player_4\\ControllerType", &inputSettings.players[4].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_4\\BodyColor\\Left", &inputSettings.players[4].body_color_left, 0u },
        { nullptr, "controller\\player_4\\BodyColor\\Right", &inputSettings.players[4].body_color_right, 0u },
        { nullptr, "controller\\player_4\\ButtonColor\\Left", &inputSettings.players[4].button_color_left, 0u },
        { nullptr, "controller\\player_4\\ButtonColor\\Right", &inputSettings.players[4].button_color_right, 0u },

        {nullptr, "controller\\player_5\\Button\\A", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_5\\Button\\B", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_5\\Button\\X", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_5\\Button\\Y", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_5\\Button\\LStick", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_5\\Button\\RStick", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_5\\Button\\L", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_5\\Button\\R", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_5\\Button\\ZL", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_5\\Button\\ZR", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_5\\Button\\Plus", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_5\\Button\\Minus", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_5\\Button\\DLeft", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_5\\Button\\DUp", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_5\\Button\\DRight", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_5\\Button\\DDown", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_5\\Button\\SLLeft", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_5\\Button\\SRLeft", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_5\\Button\\Home", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_5\\Button\\Screenshot", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_5\\Button\\SLRight", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_5\\Button\\SRRight", &inputSettings.players[5].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_5\\Analog\\LStick", &inputSettings.players[5].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_5\\Analog\\RStick", &inputSettings.players[5].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_5\\Motion\\Left", &inputSettings.players[5].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_5\\Motion\\Right", &inputSettings.players[5].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {NXInputSetting::Player5VibrationEnabled, "controller\\player_5\\Vibration\\Enabled", &inputSettings.players[5].vibration_enabled, true},
        {NXInputSetting::Player5VibrationStrength, "controller\\player_5\\Vibration\\Strength", &inputSettings.players[5].vibration_strength, 100},
        {nullptr, "controller\\player_5\\ProfileName", &inputSettings.players[5].profile_name, ""},
        {nullptr, "controller\\player_5\\Vibration\\UseSystem", &inputSettings.players[5].use_system_vibrator, false},
        { nullptr, "controller\\player_5\\Connected", &inputSettings.players[5].connected, false },
        { nullptr, "controller\\player_5\\ControllerType", &inputSettings.players[5].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_5\\BodyColor\\Left", &inputSettings.players[5].body_color_left, 0u },
        { nullptr, "controller\\player_5\\BodyColor\\Right", &inputSettings.players[5].body_color_right, 0u },
        { nullptr, "controller\\player_5\\ButtonColor\\Left", &inputSettings.players[5].button_color_left, 0u },
        { nullptr, "controller\\player_5\\ButtonColor\\Right", &inputSettings.players[5].button_color_right, 0u },

        {nullptr, "controller\\player_6\\Button\\A", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_6\\Button\\B", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_6\\Button\\X", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_6\\Button\\Y", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_6\\Button\\LStick", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_6\\Button\\RStick", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_6\\Button\\L", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_6\\Button\\R", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_6\\Button\\ZL", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_6\\Button\\ZR", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_6\\Button\\Plus", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_6\\Button\\Minus", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_6\\Button\\DLeft", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_6\\Button\\DUp", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_6\\Button\\DRight", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_6\\Button\\DDown", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_6\\Button\\SLLeft", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_6\\Button\\SRLeft", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_6\\Button\\Home", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_6\\Button\\Screenshot", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_6\\Button\\SLRight", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_6\\Button\\SRRight", &inputSettings.players[6].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_6\\Analog\\LStick", &inputSettings.players[6].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_6\\Analog\\RStick", &inputSettings.players[6].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_6\\Motion\\Left", &inputSettings.players[6].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_6\\Motion\\Right", &inputSettings.players[6].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {NXInputSetting::Player6VibrationEnabled, "controller\\player_6\\Vibration\\Enabled", &inputSettings.players[6].vibration_enabled, true},
        {NXInputSetting::Player6VibrationStrength, "controller\\player_6\\Vibration\\Strength", &inputSettings.players[6].vibration_strength, 100},
        {nullptr, "controller\\player_6\\ProfileName", &inputSettings.players[6].profile_name, ""},
        {nullptr, "controller\\player_6\\Vibration\\UseSystem", &inputSettings.players[6].use_system_vibrator, false},
        { nullptr, "controller\\player_6\\Connected", &inputSettings.players[6].connected, false },
        { nullptr, "controller\\player_6\\ControllerType", &inputSettings.players[6].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_6\\BodyColor\\Left", &inputSettings.players[6].body_color_left, 0u },
        { nullptr, "controller\\player_6\\BodyColor\\Right", &inputSettings.players[6].body_color_right, 0u },
        { nullptr, "controller\\player_6\\ButtonColor\\Left", &inputSettings.players[6].button_color_left, 0u },
        { nullptr, "controller\\player_6\\ButtonColor\\Right", &inputSettings.players[6].button_color_right, 0u },

        {nullptr, "controller\\player_7\\Button\\A", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_7\\Button\\B", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_7\\Button\\X", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_7\\Button\\Y", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_7\\Button\\LStick", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_7\\Button\\RStick", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_7\\Button\\L", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_7\\Button\\R", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_7\\Button\\ZL", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_7\\Button\\ZR", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_7\\Button\\Plus", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_7\\Button\\Minus", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_7\\Button\\DLeft", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_7\\Button\\DUp", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_7\\Button\\DRight", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_7\\Button\\DDown", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_7\\Button\\SLLeft", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_7\\Button\\SRLeft", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_7\\Button\\Home", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_7\\Button\\Screenshot", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_7\\Button\\SLRight", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_7\\Button\\SRRight", &inputSettings.players[7].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_7\\Analog\\LStick", &inputSettings.players[7].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_7\\Analog\\RStick", &inputSettings.players[7].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_7\\Motion\\Left", &inputSettings.players[7].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_7\\Motion\\Right", &inputSettings.players[7].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {NXInputSetting::Player7VibrationEnabled, "controller\\player_7\\Vibration\\Enabled", &inputSettings.players[7].vibration_enabled, true},
        {NXInputSetting::Player7VibrationStrength, "controller\\player_7\\Vibration\\Strength", &inputSettings.players[7].vibration_strength, 100},
        {nullptr, "controller\\player_7\\ProfileName", &inputSettings.players[7].profile_name, ""},
        {nullptr, "controller\\player_7\\Vibration\\UseSystem", &inputSettings.players[7].use_system_vibrator, false},
        { nullptr, "controller\\player_7\\Connected", &inputSettings.players[7].connected, false },
        { nullptr, "controller\\player_7\\ControllerType", &inputSettings.players[7].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_7\\BodyColor\\Left", &inputSettings.players[7].body_color_left, 0u },
        { nullptr, "controller\\player_7\\BodyColor\\Right", &inputSettings.players[7].body_color_right, 0u },
        { nullptr, "controller\\player_7\\ButtonColor\\Left", &inputSettings.players[7].button_color_left, 0u },
        { nullptr, "controller\\player_7\\ButtonColor\\Right", &inputSettings.players[7].button_color_right, 0u },

        {nullptr, "controller\\player_8\\Button\\A", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_8\\Button\\B", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_8\\Button\\X", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_8\\Button\\Y", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_8\\Button\\LStick", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_8\\Button\\RStick", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_8\\Button\\L", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_8\\Button\\R", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_8\\Button\\ZL", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_8\\Button\\ZR", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_8\\Button\\Plus", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_8\\Button\\Minus", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_8\\Button\\DLeft", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_8\\Button\\DUp", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_8\\Button\\DRight", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_8\\Button\\DDown", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_8\\Button\\SLLeft", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_8\\Button\\SRLeft", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_8\\Button\\Home", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_8\\Button\\Screenshot", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_8\\Button\\SLRight", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_8\\Button\\SRRight", &inputSettings.players[8].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_8\\Analog\\LStick", &inputSettings.players[8].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_8\\Analog\\RStick", &inputSettings.players[8].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_8\\Motion\\Left", &inputSettings.players[8].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_8\\Motion\\Right", &inputSettings.players[8].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {nullptr, "controller\\player_8\\Vibration\\Enabled", &inputSettings.players[8].vibration_enabled, true},
        {nullptr, "controller\\player_8\\Vibration\\Strength", &inputSettings.players[8].vibration_strength, 100},
        {nullptr, "controller\\player_8\\ProfileName", &inputSettings.players[8].profile_name, ""},
        {nullptr, "controller\\player_8\\Vibration\\UseSystem", &inputSettings.players[8].use_system_vibrator, false},
        { nullptr, "controller\\player_8\\Connected", &inputSettings.players[8].connected, false },
        { nullptr, "controller\\player_8\\ControllerType", &inputSettings.players[8].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_8\\BodyColor\\Left", &inputSettings.players[8].body_color_left, 0u },
        { nullptr, "controller\\player_8\\BodyColor\\Right", &inputSettings.players[8].body_color_right, 0u },
        { nullptr, "controller\\player_8\\ButtonColor\\Left", &inputSettings.players[8].button_color_left, 0u },
        { nullptr, "controller\\player_8\\ButtonColor\\Right", &inputSettings.players[8].button_color_right, 0u },

        {nullptr, "controller\\player_9\\Button\\A", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::A], ""},
        {nullptr, "controller\\player_9\\Button\\B", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::B], ""},
        {nullptr, "controller\\player_9\\Button\\X", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::X], ""},
        {nullptr, "controller\\player_9\\Button\\Y", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::Y], ""},
        {nullptr, "controller\\player_9\\Button\\LStick", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::LStick], ""},
        {nullptr, "controller\\player_9\\Button\\RStick", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::RStick], ""},
        {nullptr, "controller\\player_9\\Button\\L", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::L], ""},
        {nullptr, "controller\\player_9\\Button\\R", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::R], ""},
        {nullptr, "controller\\player_9\\Button\\ZL", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::ZL], ""},
        {nullptr, "controller\\player_9\\Button\\ZR", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::ZR], ""},
        {nullptr, "controller\\player_9\\Button\\Plus", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::Plus], ""},
        {nullptr, "controller\\player_9\\Button\\Minus", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::Minus], ""},
        {nullptr, "controller\\player_9\\Button\\DLeft", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::DLeft], ""},
        {nullptr, "controller\\player_9\\Button\\DUp", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::DUp], ""},
        {nullptr, "controller\\player_9\\Button\\DRight", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::DRight], ""},
        {nullptr, "controller\\player_9\\Button\\DDown", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::DDown], ""},
        {nullptr, "controller\\player_9\\Button\\SLLeft", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::SLLeft], ""},
        {nullptr, "controller\\player_9\\Button\\SRLeft", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::SRLeft], ""},
        {nullptr, "controller\\player_9\\Button\\Home", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::Home], ""},
        {nullptr, "controller\\player_9\\Button\\Screenshot", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::Screenshot], ""},
        {nullptr, "controller\\player_9\\Button\\SLRight", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::SLRight], ""},
        {nullptr, "controller\\player_9\\Button\\SRRight", &inputSettings.players[9].buttons[(size_t)NativeButtonValues::SRRight], ""},
        {nullptr, "controller\\player_9\\Analog\\LStick", &inputSettings.players[9].analogs[(size_t)NativeAnalogValues::LStick], ""},
        {nullptr, "controller\\player_9\\Analog\\RStick", &inputSettings.players[9].analogs[(size_t)NativeAnalogValues::RStick], ""},
        {nullptr, "controller\\player_9\\Motion\\Left", &inputSettings.players[9].motions[(size_t)NativeMotionValues::MotionLeft], ""},
        {nullptr, "controller\\player_9\\Motion\\Right", &inputSettings.players[9].motions[(size_t)NativeMotionValues::MotionRight], ""},
        {nullptr, "controller\\player_9\\Vibration\\Enabled", &inputSettings.players[9].vibration_enabled, true},
        {nullptr, "controller\\player_9\\Vibration\\Strength", &inputSettings.players[9].vibration_strength, 100},
        {nullptr, "controller\\player_9\\ProfileName", &inputSettings.players[9].profile_name, ""},
        {nullptr, "controller\\player_9\\Vibration\\UseSystem", &inputSettings.players[9].use_system_vibrator, false},
        { nullptr, "controller\\player_9\\Connected", &inputSettings.players[9].connected, false },
        { nullptr, "controller\\player_9\\ControllerType", &inputSettings.players[9].controller_type, ControllerType::ProController },
        { nullptr, "controller\\player_9\\BodyColor\\Left", &inputSettings.players[9].body_color_left, 0u },
        { nullptr, "controller\\player_9\\BodyColor\\Right", &inputSettings.players[9].body_color_right, 0u },
        { nullptr, "controller\\player_9\\ButtonColor\\Left", &inputSettings.players[9].button_color_left, 0u },
        { nullptr, "controller\\player_9\\ButtonColor\\Right", &inputSettings.players[9].button_color_right, 0u },
        {nullptr, "controller\\ringcon_analogs", &inputSettings.ringcon_analogs, ""},
        {NXInputSetting::SystemVibrationEnabled, "controller\\vibration_enabled", &inputSettings.global_vibration_enabled, true},
        {NXInputSetting::SystemEnableAccurateVibrations, "controller\\enable_accurate_vibrations", &inputSettings.global_enable_accurate_vibrations, false},
        {NXInputSetting::GameVibrationEnabled, "controller\\vibration_enabled", &inputSettings.vibration_enabled, NXInputSetting::SystemVibrationEnabled},
        {NXInputSetting::GameEnableAccurateVibrations, "controller\\enable_accurate_vibrations", &inputSettings.enable_accurate_vibrations, NXInputSetting::SystemEnableAccurateVibrations},
};

void LoadStoreSetting(const InputSetting & setting, const char * id)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        *setting.value.boolValue = g_settings->GetBool(id);
        break;
    case SettingType::IntValue:
        *setting.value.intValue = g_settings->GetInt(id);
        break;
    case SettingType::UIntValue:
        *setting.value.uintValue = static_cast<uint32_t>(g_settings->GetInt(id));
        break;
    case SettingType::String:
        *setting.value.stringValue = g_settings->GetString(id);
        break;
    case SettingType::ControllerTypeValue:
        *setting.value.controllerType = static_cast<ControllerType>(g_settings->GetInt(id));
        break;
    }
}

StoreKind StoreKindOf(const InputSetting & setting)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        return StoreKind::Bool;
    case SettingType::String:
        return StoreKind::String;
    default:
        return StoreKind::Int;
    }
}

bool IsPersisted(const InputSetting & setting)
{
    return setting.json_path != nullptr;
}

JsonValue JsonSettingValue(const InputSetting & setting, const JsonValue & root)
{
    return setting.json_path != nullptr ? JsonGetNestedValue(root, setting.json_path) : JsonValue();
}

void SetJsonSettingValue(const InputSetting & setting, JsonValue & root, const JsonValue & value)
{
    JsonSetNestedValue(root, setting.json_path, value);
}

void InheritFallback(InputSetting & setting, const InputSetting & fallbackSetting)
{
    setting.defaults = fallbackSetting.defaults;
    setting.debugSetting = fallbackSetting.debugSetting;
}

void ApplyDefault(const InputSetting & setting)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        *setting.value.boolValue = setting.defaults.boolValue;
        break;
    case SettingType::IntValue:
        *setting.value.intValue = setting.defaults.intValue;
        break;
    case SettingType::UIntValue:
        *setting.value.uintValue = setting.defaults.uintValue;
        break;
    case SettingType::String:
        *setting.value.stringValue = setting.defaults.stringValue;
        break;
    case SettingType::ControllerTypeValue:
        *setting.value.controllerType = setting.defaults.controllerType;
        break;
    }
}

void ReadJsonSetting(const InputSetting & setting, const JsonValue & root)
{
    JsonValue value = JsonGetNestedValue(root, setting.json_path);
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        if (value.isBool())
        {
            *setting.value.boolValue = value.asBool();
        }
        break;
    case SettingType::IntValue:
        if (value.isInt())
        {
            *setting.value.intValue = static_cast<int32_t>(value.asInt64());
        }
        break;
    case SettingType::UIntValue:
        if (value.isInt())
        {
            *setting.value.uintValue = static_cast<uint32_t>(value.asUInt64());
        }
        break;
    case SettingType::String:
        if (value.isString())
        {
            *setting.value.stringValue = value.asString();
        }
        break;
    case SettingType::ControllerTypeValue:
        if (value.isString())
        {
            *setting.value.controllerType = ControllerTypeFromString(value.asString());
        }
        break;
    }
}

void StoreSetting(const InputSetting & setting)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        g_settings->SetDefaultBool(setting.identifier, setting.defaults.boolValue);
        g_settings->SetBool(setting.identifier, *setting.value.boolValue);
        break;
    case SettingType::IntValue:
        g_settings->SetDefaultInt(setting.identifier, setting.defaults.intValue);
        g_settings->SetInt(setting.identifier, *setting.value.intValue);
        break;
    case SettingType::UIntValue:
        g_settings->SetDefaultInt(setting.identifier, static_cast<int32_t>(setting.defaults.uintValue));
        g_settings->SetInt(setting.identifier, static_cast<int32_t>(*setting.value.uintValue));
        break;
    case SettingType::String:
        g_settings->SetDefaultString(setting.identifier, setting.defaults.stringValue);
        g_settings->SetString(setting.identifier, setting.value.stringValue->c_str());
        break;
    case SettingType::ControllerTypeValue:
        g_settings->SetDefaultInt(setting.identifier, static_cast<int32_t>(setting.defaults.controllerType));
        g_settings->SetInt(setting.identifier, static_cast<int32_t>(*setting.value.controllerType));
        break;
    }
}

void WriteJsonSetting(const InputSetting & setting, JsonValue & root, bool always)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        if (always || *setting.value.boolValue != setting.defaults.boolValue)
        {
            JsonSetNestedValue(root, setting.json_path, *setting.value.boolValue);
        }
        break;
    case SettingType::IntValue:
        if (always || *setting.value.intValue != setting.defaults.intValue)
        {
            JsonSetNestedValue(root, setting.json_path, *setting.value.intValue);
        }
        break;
    case SettingType::UIntValue:
        if (always || *setting.value.uintValue != setting.defaults.uintValue)
        {
            JsonSetNestedValue(root, setting.json_path, *setting.value.uintValue);
        }
        break;
    case SettingType::String:
        if (always || *setting.value.stringValue != setting.defaults.stringValue)
        {
            JsonSetNestedValue(root, setting.json_path, *setting.value.stringValue);
        }
        break;
    case SettingType::ControllerTypeValue:
        if (always || *setting.value.controllerType != setting.defaults.controllerType)
        {
            JsonSetNestedValue(root, setting.json_path, ControllerTypeToString(*setting.value.controllerType));
        }
        break;
    }
}

void InputSettingChanged(const char * setting, void * /*userData*/)
{
    ModuleSettingTable::SettingChanged(settings, SettingsSection, setting);
}

void GameSettingsChanged(const char * /*setting*/, void * /*userData*/)
{
    ModuleSettingTable::LoadGameSettings(settings, SettingsSection);
}

void InitializeInputSettingDefaults()
{
    inputSettings.vibration_enabled = true;
    inputSettings.enable_accurate_vibrations = false;
    inputSettings.enable_raw_input = false;
    inputSettings.enable_joycon_driver = true;
    inputSettings.enable_procon_driver = false;
    inputSettings.udp_input_servers = "127.0.0.1:26760";
    inputSettings.enable_udp_controller = false;
    inputSettings.tas_enable = false;
    inputSettings.tas_loop = false;
    inputSettings.mouse_panning = false;
    inputSettings.mouse_enabled = false;
    inputSettings.mouse_panning_x_sensitivity = 50;
    inputSettings.mouse_panning_y_sensitivity = 50;
    inputSettings.mouse_panning_deadzone_counterweight = 20;
    inputSettings.mouse_panning_decay_strength = 18;
    inputSettings.mouse_panning_min_decay = 6;
    inputSettings.emulate_analog_keyboard = false;
    inputSettings.touch_device = "min_x:100,min_y:50,max_x:1800,max_y:850";
    inputSettings.touch_from_button_map_index = 0;
}

InputSetting::InputSetting(const char * id, const char * path, bool * val, bool defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::Boolean)
{
    defaults.boolValue = defaultValue;
    value.boolValue = val;
}

InputSetting::InputSetting(const char * id, const char * path, int32_t * val, int32_t defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::IntValue)
{
    defaults.intValue = defaultValue;
    value.intValue = val;
}

InputSetting::InputSetting(const char * id, const char * path, uint32_t * val, uint32_t defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::UIntValue)
{
    defaults.uintValue = defaultValue;
    value.uintValue = val;
}

InputSetting::InputSetting(const char * id, const char * path, ControllerType * val, ControllerType defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::ControllerTypeValue)
{
    defaults.controllerType = defaultValue;
    value.controllerType = val;
}

InputSetting::InputSetting(const char * id, const char * path, std::string * val, const char * defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::String)
{
    defaults.stringValue = defaultValue;
    value.stringValue = val;
}

InputSetting::InputSetting(const char * id, const char * path, bool * val, const char * fallbackId) :
    InputSetting(id, path, val, false)
{
    fallback = fallbackId;
}
} // namespace

void SetupInputSettings(void)
{
    InitializeInputSettingDefaults();
    ModuleSettingTable::SetupSettings(settings, SettingsSection, InputSettingChanged, GameSettingsChanged);
}

void CleanupInputSettings(void)
{
    ModuleSettingTable::CleanupSettings(settings, InputSettingChanged, GameSettingsChanged);
}

void SaveInputSettings(void)
{
    ModuleSettingTable::SaveSettings(settings, SettingsSection);
}
