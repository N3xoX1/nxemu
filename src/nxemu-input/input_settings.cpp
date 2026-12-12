#include "input_settings.h"
#include "input_settings_identifiers.h"
#include <array>
#include <common/json_util.h>
#include <iterator>
#include <nxemu-core/settings/module_setting_table.h>
#include <nxemu-module-spec/base.h>
#include <string>
#include <string_view>
#include <utility>

extern IModuleSettings * g_settings;

InputSettings inputSettings{};

namespace
{
constexpr const char * INPUT_SETTINGS_SECTION = "nxemu-input";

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
    InputSetting() = default;
    InputSetting(const char * id, std::string path, bool * val, bool defaultValue);
    InputSetting(const char * id, std::string path, int32_t * val, int32_t defaultValue);
    InputSetting(const char * id, std::string path, uint32_t * val, uint32_t defaultValue);
    InputSetting(const char * id, std::string path, std::string * val, const char * defaultValue);
    InputSetting(const char * id, std::string path, ControllerType * val, ControllerType defaultValue);
    InputSetting(const char * id, std::string path, bool * val, const char * fallbackId);

    const char * identifier{nullptr};
    std::string json_path;
    SettingType settingType{SettingType::Boolean};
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
    } defaults{};
    union
    {
        bool * boolValue;
        int32_t * intValue;
        uint32_t * uintValue;
        std::string * stringValue;
        ControllerType * controllerType;
    } value{};
};

constexpr const char * PLAYER_VIBRATION_ENABLED_IDS[] = {
    NXInputSetting::Player0VibrationEnabled,
    NXInputSetting::Player1VibrationEnabled,
    NXInputSetting::Player2VibrationEnabled,
    NXInputSetting::Player3VibrationEnabled,
    NXInputSetting::Player4VibrationEnabled,
    NXInputSetting::Player5VibrationEnabled,
    NXInputSetting::Player6VibrationEnabled,
    NXInputSetting::Player7VibrationEnabled,
};

constexpr const char * PLAYER_VIBRATION_STRENGTH_IDS[] = {
    NXInputSetting::Player0VibrationStrength,
    NXInputSetting::Player1VibrationStrength,
    NXInputSetting::Player2VibrationStrength,
    NXInputSetting::Player3VibrationStrength,
    NXInputSetting::Player4VibrationStrength,
    NXInputSetting::Player5VibrationStrength,
    NXInputSetting::Player6VibrationStrength,
    NXInputSetting::Player7VibrationStrength,
};

constexpr size_t PLAYER_SETTING_COUNT = 36;

std::array<InputSetting, PLAYER_SETTING_COUNT> PlayerSettings(size_t index)
{
    const std::string path = "controller\\player_" + std::to_string(index) + "\\";
    const bool firstPlayer = index == 0;
    const char * vibrationEnabledId = index < std::size(PLAYER_VIBRATION_ENABLED_IDS) ? PLAYER_VIBRATION_ENABLED_IDS[index] : nullptr;
    const char * vibrationStrengthId = index < std::size(PLAYER_VIBRATION_STRENGTH_IDS) ? PLAYER_VIBRATION_STRENGTH_IDS[index] : nullptr;
    InputPlayer & player = inputSettings.players[index];

    return std::to_array<InputSetting>({
        {nullptr, path + "Button\\A", &player.buttons[(size_t)NativeButtonValues::A], firstPlayer ? "engine:keyboard,code:67,toggle:0" : ""},
        {nullptr, path + "Button\\B", &player.buttons[(size_t)NativeButtonValues::B], firstPlayer ? "engine:keyboard,code:88,toggle:0" : ""},
        {nullptr, path + "Button\\X", &player.buttons[(size_t)NativeButtonValues::X], firstPlayer ? "engine:keyboard,code:86,toggle:0" : ""},
        {nullptr, path + "Button\\Y", &player.buttons[(size_t)NativeButtonValues::Y], firstPlayer ? "engine:keyboard,code:90,toggle:0" : ""},
        {nullptr, path + "Button\\LStick", &player.buttons[(size_t)NativeButtonValues::LStick], firstPlayer ? "engine:keyboard,code:70,toggle:0" : ""},
        {nullptr, path + "Button\\RStick", &player.buttons[(size_t)NativeButtonValues::RStick], firstPlayer ? "engine:keyboard,code:71,toggle:0" : ""},
        {nullptr, path + "Button\\L", &player.buttons[(size_t)NativeButtonValues::L], firstPlayer ? "engine:keyboard,code:81,toggle:0" : ""},
        {nullptr, path + "Button\\R", &player.buttons[(size_t)NativeButtonValues::R], firstPlayer ? "engine:keyboard,code:69,toggle:0" : ""},
        {nullptr, path + "Button\\ZL", &player.buttons[(size_t)NativeButtonValues::ZL], firstPlayer ? "engine:keyboard,code:82,toggle:0" : ""},
        {nullptr, path + "Button\\ZR", &player.buttons[(size_t)NativeButtonValues::ZR], firstPlayer ? "engine:keyboard,code:84,toggle:0" : ""},
        {nullptr, path + "Button\\Plus", &player.buttons[(size_t)NativeButtonValues::Plus], firstPlayer ? "engine:keyboard,code:77,toggle:0" : ""},
        {nullptr, path + "Button\\Minus", &player.buttons[(size_t)NativeButtonValues::Minus], firstPlayer ? "engine:keyboard,code:78,toggle:0" : ""},
        {nullptr, path + "Button\\DLeft", &player.buttons[(size_t)NativeButtonValues::DLeft], firstPlayer ? "engine:keyboard,code:37,toggle:0" : ""},
        {nullptr, path + "Button\\DUp", &player.buttons[(size_t)NativeButtonValues::DUp], firstPlayer ? "engine:keyboard,code:38,toggle:0" : ""},
        {nullptr, path + "Button\\DRight", &player.buttons[(size_t)NativeButtonValues::DRight], firstPlayer ? "engine:keyboard,code:39,toggle:0" : ""},
        {nullptr, path + "Button\\DDown", &player.buttons[(size_t)NativeButtonValues::DDown], firstPlayer ? "engine:keyboard,code:40,toggle:0" : ""},
        {nullptr, path + "Button\\SLLeft", &player.buttons[(size_t)NativeButtonValues::SLLeft], firstPlayer ? "engine:keyboard,code:81,toggle:0" : ""},
        {nullptr, path + "Button\\SRLeft", &player.buttons[(size_t)NativeButtonValues::SRLeft], firstPlayer ? "engine:keyboard,code:69,toggle:0" : ""},
        {nullptr, path + "Button\\Home", &player.buttons[(size_t)NativeButtonValues::Home], firstPlayer ? "engine:keyboard,code:0,toggle:0" : ""},
        {nullptr, path + "Button\\Screenshot", &player.buttons[(size_t)NativeButtonValues::Screenshot], firstPlayer ? "engine:keyboard,code:0,toggle:0" : ""},
        {nullptr, path + "Button\\SLRight", &player.buttons[(size_t)NativeButtonValues::SLRight], firstPlayer ? "engine:keyboard,code:81,toggle:0" : ""},
        {nullptr, path + "Button\\SRRight", &player.buttons[(size_t)NativeButtonValues::SRRight], firstPlayer ? "engine:keyboard,code:69,toggle:0" : ""},
        {nullptr, path + "Analog\\LStick", &player.analogs[(size_t)NativeAnalogValues::LStick], firstPlayer ? "engine:analog_from_button,up:engine$0keyboard$1code$087$1toggle$00,left:engine$0keyboard$1code$065$1toggle$00,modifier:engine$0keyboard$1code$016$1toggle$00,down:engine$0keyboard$1code$083$1toggle$00,right:engine$0keyboard$1code$068$1toggle$00" : ""},
        {nullptr, path + "Analog\\RStick", &player.analogs[(size_t)NativeAnalogValues::RStick], firstPlayer ? "engine:analog_from_button,up:engine$0keyboard$1code$073$1toggle$00,left:engine$0keyboard$1code$074$1toggle$00,modifier:engine$0keyboard$1code$00$1toggle$00,down:engine$0keyboard$1code$075$1toggle$00,right:engine$0keyboard$1code$076$1toggle$00" : ""},
        {nullptr, path + "Motion\\Left", &player.motions[(size_t)NativeMotionValues::MotionLeft], firstPlayer ? "engine:keyboard,code:55,toggle:0" : ""},
        {nullptr, path + "Motion\\Right", &player.motions[(size_t)NativeMotionValues::MotionRight], firstPlayer ? "engine:keyboard,code:56,toggle:0" : ""},
        {vibrationEnabledId, path + "Vibration\\Enabled", &player.vibration_enabled, true},
        {vibrationStrengthId, path + "Vibration\\Strength", &player.vibration_strength, 100},
        {nullptr, path + "ProfileName", &player.profile_name, ""},
        {nullptr, path + "Vibration\\UseSystem", &player.use_system_vibrator, false},
        {nullptr, path + "Connected", &player.connected, firstPlayer},
        {nullptr, path + "ControllerType", &player.controller_type, ControllerType::ProController},
        {nullptr, path + "BodyColor\\Left", &player.body_color_left, 0u},
        {nullptr, path + "BodyColor\\Right", &player.body_color_right, 0u},
        {nullptr, path + "ButtonColor\\Left", &player.button_color_left, 0u},
        {nullptr, path + "ButtonColor\\Right", &player.button_color_right, 0u},
    });
}

const InputSetting COMMON_INPUT_SETTINGS[] = {
    {nullptr, "controller\\ringcon_analogs", &inputSettings.ringcon_analogs, ""},
    {NXInputSetting::SystemVibrationEnabled, "controller\\vibration_enabled", &inputSettings.global_vibration_enabled, true},
    {NXInputSetting::SystemEnableAccurateVibrations, "controller\\enable_accurate_vibrations", &inputSettings.global_enable_accurate_vibrations, false},
    {NXInputSetting::GameVibrationEnabled, "controller\\vibration_enabled", &inputSettings.vibration_enabled, NXInputSetting::SystemVibrationEnabled},
    {NXInputSetting::GameEnableAccurateVibrations, "controller\\enable_accurate_vibrations", &inputSettings.enable_accurate_vibrations, NXInputSetting::SystemEnableAccurateVibrations},
};

// ModuleSettingTable takes a plain array, so every row is copied into one
struct InputSettingTable
{
    InputSettingTable()
    {
        InputSetting * next = rows;
        for (size_t player = 0; player < INPUT_MAX_PLAYERS; player++)
        {
            for (InputSetting & setting : PlayerSettings(player))
            {
                *next++ = std::move(setting);
            }
        }
        for (const InputSetting & setting : COMMON_INPUT_SETTINGS)
        {
            *next++ = setting;
        }
    }

    InputSetting rows[INPUT_MAX_PLAYERS * PLAYER_SETTING_COUNT + std::size(COMMON_INPUT_SETTINGS)];
};

InputSettingTable settingTable;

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
    return !setting.json_path.empty();
}

JsonValue JsonSettingValue(const InputSetting & setting, const JsonValue & root)
{
    return IsPersisted(setting) ? JsonGetNestedValue(root, setting.json_path.c_str()) : JsonValue();
}

void SetJsonSettingValue(const InputSetting & setting, JsonValue & root, const JsonValue & value)
{
    JsonSetNestedValue(root, setting.json_path.c_str(), value);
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
    JsonValue value = JsonGetNestedValue(root, setting.json_path.c_str());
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
            JsonSetNestedValue(root, setting.json_path.c_str(), *setting.value.boolValue);
        }
        break;
    case SettingType::IntValue:
        if (always || *setting.value.intValue != setting.defaults.intValue)
        {
            JsonSetNestedValue(root, setting.json_path.c_str(), *setting.value.intValue);
        }
        break;
    case SettingType::UIntValue:
        if (always || *setting.value.uintValue != setting.defaults.uintValue)
        {
            JsonSetNestedValue(root, setting.json_path.c_str(), *setting.value.uintValue);
        }
        break;
    case SettingType::String:
        if (always || *setting.value.stringValue != setting.defaults.stringValue)
        {
            JsonSetNestedValue(root, setting.json_path.c_str(), *setting.value.stringValue);
        }
        break;
    case SettingType::ControllerTypeValue:
        if (always || *setting.value.controllerType != setting.defaults.controllerType)
        {
            JsonSetNestedValue(root, setting.json_path.c_str(), ControllerTypeToString(*setting.value.controllerType));
        }
        break;
    }
}

void InputSettingChanged(const char * setting, void * /*userData*/)
{
    ModuleSettingTable::SettingChanged(settingTable.rows, INPUT_SETTINGS_SECTION, setting);
}

void GameSettingsChanged(const char * /*setting*/, void * /*userData*/)
{
    ModuleSettingTable::LoadGameSettings(settingTable.rows, INPUT_SETTINGS_SECTION);
}

void InitializeInputSettingDefaults()
{
    inputSettings.vibration_enabled = true;
    inputSettings.enable_accurate_vibrations = false;
    inputSettings.enable_raw_input = false;
    inputSettings.enable_joycon_driver = true;
    inputSettings.enable_procon_driver = false;
    inputSettings.mouse_panning = false;
    inputSettings.mouse_enabled = false;
    inputSettings.mouse_panning_x_sensitivity = 50;
    inputSettings.mouse_panning_y_sensitivity = 50;
    inputSettings.mouse_panning_deadzone_counterweight = 20;
    inputSettings.mouse_panning_decay_strength = 18;
    inputSettings.mouse_panning_min_decay = 6;
    inputSettings.emulate_analog_keyboard = false;
}

InputSetting::InputSetting(const char * id, std::string path, bool * val, bool defaultValue) :
    identifier(id),
    json_path(std::move(path)),
    settingType(SettingType::Boolean)
{
    defaults.boolValue = defaultValue;
    value.boolValue = val;
}

InputSetting::InputSetting(const char * id, std::string path, int32_t * val, int32_t defaultValue) :
    identifier(id),
    json_path(std::move(path)),
    settingType(SettingType::IntValue)
{
    defaults.intValue = defaultValue;
    value.intValue = val;
}

InputSetting::InputSetting(const char * id, std::string path, uint32_t * val, uint32_t defaultValue) :
    identifier(id),
    json_path(std::move(path)),
    settingType(SettingType::UIntValue)
{
    defaults.uintValue = defaultValue;
    value.uintValue = val;
}

InputSetting::InputSetting(const char * id, std::string path, ControllerType * val, ControllerType defaultValue) :
    identifier(id),
    json_path(std::move(path)),
    settingType(SettingType::ControllerTypeValue)
{
    defaults.controllerType = defaultValue;
    value.controllerType = val;
}

InputSetting::InputSetting(const char * id, std::string path, std::string * val, const char * defaultValue) :
    identifier(id),
    json_path(std::move(path)),
    settingType(SettingType::String)
{
    defaults.stringValue = defaultValue;
    value.stringValue = val;
}

InputSetting::InputSetting(const char * id, std::string path, bool * val, const char * fallbackId) :
    InputSetting(id, std::move(path), val, false)
{
    fallback = fallbackId;
}
} // namespace

void SetupInputSettings(void)
{
    InitializeInputSettingDefaults();
    ModuleSettingTable::SetupSettings(settingTable.rows, INPUT_SETTINGS_SECTION, InputSettingChanged, GameSettingsChanged);
}

void CleanupInputSettings(void)
{
    ModuleSettingTable::CleanupSettings(settingTable.rows, InputSettingChanged, GameSettingsChanged);
}

void SaveInputSettings(void)
{
    ModuleSettingTable::SaveSettings(settingTable.rows, INPUT_SETTINGS_SECTION);
}
