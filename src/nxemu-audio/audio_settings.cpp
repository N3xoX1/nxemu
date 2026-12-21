#include "audio_settings.h"
#include "audio_settings_identifiers.h"
#include <algorithm>
#include <common/json_util.h>
#include <nxemu-core/settings/module_setting_table.h>
#include <nxemu-module-spec/base.h>

extern IModuleSettings * g_settings;

AudioSettings audioSettings{};

const char * AudioEngineToString(AudioCore::Sink::AudioEngine value)
{
    switch (value)
    {
    case AudioCore::Sink::AudioEngine::Auto: return "auto";
    case AudioCore::Sink::AudioEngine::Cubeb: return "cubeb";
    case AudioCore::Sink::AudioEngine::Sdl2: return "sdl2";
    case AudioCore::Sink::AudioEngine::Null: return "null";
    case AudioCore::Sink::AudioEngine::Oboe: return "oboe";
    }
    return "auto";
}

AudioCore::Sink::AudioEngine AudioEngineFromString(std::string_view str)
{
    if (str == "cubeb") return AudioCore::Sink::AudioEngine::Cubeb;
    if (str == "sdl2") return AudioCore::Sink::AudioEngine::Sdl2;
    if (str == "null") return AudioCore::Sink::AudioEngine::Null;
    if (str == "oboe") return AudioCore::Sink::AudioEngine::Oboe;
    return AudioCore::Sink::AudioEngine::Auto;
}

namespace
{
constexpr const char * AUDIO_SETTINGS_SECTION = "nxemu-audio";

enum class SettingType
{
    Boolean,
    String,
    U8Ranged,
    AudioEngine,
};

class AudioSetting
{
public:
    AudioSetting(const char * id, const char * path, bool * val, bool defaultValue);
    AudioSetting(const char * id, const char * path, std::string * val, const char * defaultValue);
    AudioSetting(const char * id, const char * path, uint8_t * val, int32_t defaultValue, int32_t minValue, int32_t maxValue);
    AudioSetting(const char * id, const char * path, AudioCore::Sink::AudioEngine * val, AudioCore::Sink::AudioEngine defaultValue);

    const char * identifier;
    const char * json_path;
    SettingType settingType;
    // Required by ModuleSettingTable; no audio setting has a per-game value or is a debug setting
    bool debugSetting{false};
    const char * fallback{nullptr};
    bool gameValue{false};
    int32_t minValue{0};
    int32_t maxValue{0};
    union
    {
        bool boolValue;
        const char * stringValue;
        int32_t intValue;
        AudioCore::Sink::AudioEngine audioEngine;
    } defaults;
    union
    {
        bool * boolValue;
        std::string * stringValue;
        uint8_t * u8Value;
        AudioCore::Sink::AudioEngine * audioEngine;
    } value;
};

AudioSetting settings[] = {
    {NXAudioSetting::SinkId, "audio\\sink_id", &audioSettings.sink_id, AudioCore::Sink::AudioEngine::Auto},
    {NXAudioSetting::OutputDeviceId, "audio\\output_device_id", &audioSettings.output_device_id, "auto"},
    {NXAudioSetting::InputDeviceId, "audio\\input_device_id", &audioSettings.input_device_id, "auto"},
    {NXAudioSetting::Volume, "audio\\volume", &audioSettings.volume, 100, 0, 200},
    {NXAudioSetting::Muted, "audio\\muted", &audioSettings.muted, false},
};

void ApplyRangedU8(const AudioSetting & setting, int32_t value)
{
    *setting.value.u8Value = static_cast<uint8_t>(std::clamp(value, setting.minValue, setting.maxValue));
}

void LoadStoreSetting(const AudioSetting & setting, const char * id)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        *setting.value.boolValue = g_settings->GetBool(id);
        break;
    case SettingType::String:
        *setting.value.stringValue = g_settings->GetString(id);
        break;
    case SettingType::U8Ranged:
        ApplyRangedU8(setting, g_settings->GetInt(id));
        break;
    case SettingType::AudioEngine:
        *setting.value.audioEngine = static_cast<AudioCore::Sink::AudioEngine>(g_settings->GetInt(id));
        break;
    }
}

StoreKind StoreKindOf(const AudioSetting & setting)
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

bool IsPersisted(const AudioSetting & setting)
{
    return setting.json_path != nullptr;
}

JsonValue JsonSettingValue(const AudioSetting & setting, const JsonValue & root)
{
    return setting.json_path != nullptr ? JsonGetNestedValue(root, setting.json_path) : JsonValue();
}

void SetJsonSettingValue(const AudioSetting & setting, JsonValue & root, const JsonValue & value)
{
    JsonSetNestedValue(root, setting.json_path, value);
}

void InheritFallback(AudioSetting & setting, const AudioSetting & fallbackSetting)
{
    setting.defaults = fallbackSetting.defaults;
    setting.minValue = fallbackSetting.minValue;
    setting.maxValue = fallbackSetting.maxValue;
}

void ApplyDefault(const AudioSetting & setting)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        *setting.value.boolValue = setting.defaults.boolValue;
        break;
    case SettingType::String:
        *setting.value.stringValue = setting.defaults.stringValue;
        break;
    case SettingType::U8Ranged:
        ApplyRangedU8(setting, setting.defaults.intValue);
        break;
    case SettingType::AudioEngine:
        *setting.value.audioEngine = setting.defaults.audioEngine;
        break;
    }
}

void ReadJsonSetting(const AudioSetting & setting, const JsonValue & root)
{
    const JsonValue value = JsonGetNestedValue(root, setting.json_path);
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        if (value.isBool())
        {
            *setting.value.boolValue = value.asBool();
        }
        break;
    case SettingType::String:
        if (value.isString())
        {
            *setting.value.stringValue = value.asString();
        }
        break;
    case SettingType::U8Ranged:
        if (value.isInt())
        {
            ApplyRangedU8(setting, static_cast<int32_t>(value.asInt64()));
        }
        break;
    case SettingType::AudioEngine:
        if (value.isString())
        {
            *setting.value.audioEngine = AudioEngineFromString(value.asString());
        }
        break;
    }
}

void StoreSetting(const AudioSetting & setting)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        g_settings->SetDefaultBool(setting.identifier, setting.defaults.boolValue);
        g_settings->SetBool(setting.identifier, *setting.value.boolValue);
        break;
    case SettingType::String:
        g_settings->SetDefaultString(setting.identifier, setting.defaults.stringValue);
        g_settings->SetString(setting.identifier, setting.value.stringValue->c_str());
        break;
    case SettingType::U8Ranged:
        g_settings->SetDefaultInt(setting.identifier, setting.defaults.intValue);
        g_settings->SetInt(setting.identifier, *setting.value.u8Value);
        break;
    case SettingType::AudioEngine:
        g_settings->SetDefaultInt(setting.identifier, static_cast<int32_t>(setting.defaults.audioEngine));
        g_settings->SetInt(setting.identifier, static_cast<int32_t>(*setting.value.audioEngine));
        break;
    }
}

void WriteJsonSetting(const AudioSetting & setting, JsonValue & root, bool always)
{
    switch (setting.settingType)
    {
    case SettingType::Boolean:
        if (always || *setting.value.boolValue != setting.defaults.boolValue)
        {
            JsonSetNestedValue(root, setting.json_path, *setting.value.boolValue);
        }
        break;
    case SettingType::String:
        if (always || *setting.value.stringValue != setting.defaults.stringValue)
        {
            JsonSetNestedValue(root, setting.json_path, *setting.value.stringValue);
        }
        break;
    case SettingType::U8Ranged:
        if (always || *setting.value.u8Value != static_cast<uint8_t>(setting.defaults.intValue))
        {
            JsonSetNestedValue(root, setting.json_path, static_cast<int32_t>(*setting.value.u8Value));
        }
        break;
    case SettingType::AudioEngine:
        if (always || *setting.value.audioEngine != setting.defaults.audioEngine)
        {
            JsonSetNestedValue(root, setting.json_path, AudioEngineToString(*setting.value.audioEngine));
        }
        break;
    }
}

void AudioSettingChanged(const char * setting, void * /*userData*/)
{
    ModuleSettingTable::SettingChanged(settings, AUDIO_SETTINGS_SECTION, setting);
}

void GameSettingsChanged(const char * /*setting*/, void * /*userData*/)
{
    ModuleSettingTable::LoadGameSettings(settings, AUDIO_SETTINGS_SECTION);
}

AudioSetting::AudioSetting(const char * id, const char * path, bool * val, bool defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::Boolean)
{
    defaults.boolValue = defaultValue;
    value.boolValue = val;
}

AudioSetting::AudioSetting(const char * id, const char * path, std::string * val, const char * defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::String)
{
    defaults.stringValue = defaultValue;
    value.stringValue = val;
}

AudioSetting::AudioSetting(const char * id, const char * path, uint8_t * val, int32_t defaultValue, int32_t minValue_, int32_t maxValue_) :
    identifier(id),
    json_path(path),
    settingType(SettingType::U8Ranged),
    minValue(minValue_),
    maxValue(maxValue_)
{
    defaults.intValue = defaultValue;
    value.u8Value = val;
}

AudioSetting::AudioSetting(const char * id, const char * path, AudioCore::Sink::AudioEngine * val, AudioCore::Sink::AudioEngine defaultValue) :
    identifier(id),
    json_path(path),
    settingType(SettingType::AudioEngine)
{
    defaults.audioEngine = defaultValue;
    value.audioEngine = val;
}
} // namespace

void SetupAudioSettings(void)
{
    audioSettings.dump_audio_commands = false;
    ModuleSettingTable::SetupSettings(settings, AUDIO_SETTINGS_SECTION, AudioSettingChanged, GameSettingsChanged);
}

void CleanupAudioSettings(void)
{
    ModuleSettingTable::CleanupSettings(settings, AudioSettingChanged, GameSettingsChanged);
}

void SaveAudioSettings(void)
{
    ModuleSettingTable::SaveSettings(settings, AUDIO_SETTINGS_SECTION);
}
