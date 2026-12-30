#include "loader_settings.h"
#include "loader_settings_identifiers.h"
#include <common/json_util.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-module-spec/base.h>
#include <common/asserts.h>

extern IModuleSettings * g_settings;

LoaderSettings loaderSettings = {};

namespace
{
    using TitleIdStringListMap = std::map<uint64_t, std::vector<std::string>>;

    enum class SettingType
    {
        BooleanValue,
        IntegerValue,
        StringValue,
        StringListValue,
        TitleIdStringListMapValue,
    };

    class LoaderSetting
    {
    public:
        LoaderSetting(const char * id, const char * path, bool * val, bool defaultValue, bool debugSetting = false);
        LoaderSetting(const char * id, const char * path, int * val, int defaultValue);
        LoaderSetting(const char * id, const char * path, std::string * val, const char * defaultValue);
        LoaderSetting(const char * id, const char * path, StringList * val);
        LoaderSetting(const char * path, TitleIdStringListMap * val);

        const char * identifier;
        const char * json_path;
        SettingType settingType;
        bool debugSetting = false;
        union
        {
            bool * boolValue;
            int * intValue;
            std::string * stringValue;
            StringList * stringList;
            TitleIdStringListMap * titleIdStringListMap;
        } setting;
        union
        {
            bool boolValue;
            int intValue;
            const char * stringValue;
        } defaultValue;
    };

    static LoaderSetting settings[] = {
        {NXLoaderSetting::CheckForUpdatedFirmware, "CheckForUpdatedFirmware", &loaderSettings.checkForUpdatedFirmware, true},
        {NXLoaderSetting::FirmwareInstallCurrent, nullptr, nullptr, 0},
        {NXLoaderSetting::FirmwareInstallTotal, nullptr, nullptr, 0},
        {NXLoaderSetting::BundledModsDirectory, "BundledModsDirectory", &loaderSettings.bundledModsDirectory, ""},
        {NXLoaderSetting::ProgramArguments, "ProgramArguments", &loaderSettings.programArguments, ""},
        {NXLoaderSetting::FindNvnFunctions, "FindNvnFunctions", &loaderSettings.findNvnFunctions, true, true},
        {"DisabledAddOns", &loaderSettings.disabled_addons},
        {"EnabledAddOns", &loaderSettings.enabled_addons},
        {"AddOnParameters", &loaderSettings.addon_params},
        {"DisabledCheats", &loaderSettings.disabled_cheats},
    };

    std::string FormatTitleId(uint64_t program_id)
    {
        char buffer[17];
        std::snprintf(buffer, sizeof(buffer), "%016llX", static_cast<unsigned long long>(program_id));
        return buffer;
    }

    bool ParseTitleId(const std::string & key, uint64_t & program_id)
    {
        if (key.size() != 16)
        {
            return false;
        }

        char * end = nullptr;
        const unsigned long long value = std::strtoull(key.c_str(), &end, 16);
        if (end == key.c_str() || (end != nullptr && *end != '\0'))
        {
            return false;
        }

        program_id = static_cast<uint64_t>(value);
        return true;
    }

    void LoadTitleIdStringListMap(TitleIdStringListMap & out, const JsonValue & value)
    {
        out.clear();
        if (!value.isObject())
        {
            return;
        }

        const JsonMembers members = value.GetMemberNames();
        for (const std::string & key : members)
        {
            uint64_t program_id = 0;
            if (!ParseTitleId(key, program_id) || !value[key].isArray())
            {
                continue;
            }

            std::vector<std::string> names;
            const JsonValue & array = value[key];
            names.reserve(array.size());
            for (uint32_t i = 0, n = array.size(); i < n; ++i)
            {
                if (array[i].isString())
                {
                    names.push_back(array[i].asString());
                }
            }
            out[program_id] = std::move(names);
        }
    }

    JsonValue SaveTitleIdStringListMap(const TitleIdStringListMap & map)
    {
        JsonValue object(JsonValueType::Object);
        for (TitleIdStringListMap::const_iterator entry = map.begin(); entry != map.end(); ++entry)
        {
            if (entry->second.empty())
            {
                continue;
            }

            JsonValue names(JsonValueType::Array);
            for (const std::string & name : entry->second)
            {
                names.Append(JsonValue(name));
            }
            object[FormatTitleId(entry->first)] = names;
        }
        return object;
    }

    void LoadStringList(StringList & out, const JsonValue & value)
    {
        out.clear();
        if (!value.isArray())
        {
            return;
        }
        out.reserve(value.size());
        for (uint32_t i = 0, n = value.size(); i < n; ++i)
        {
            if (value[i].isString())
            {
                out.push_back(value[i].asString());
            }
        }
    }

    std::string SerializeStringList(const StringList & list)
    {
        JsonValue jsonArray(JsonValueType::Array);
        for (const std::string & item : list)
        {
            jsonArray.Append(JsonValue(item));
        }
        return JsonStyledWriter().write(jsonArray);
    }

    bool IsLockedToDefault(const LoaderSetting & loaderSetting)
    {
        return loaderSetting.debugSetting && !g_settings->DebugSettingsEnabled();
    }

    void ParseStringListFromStore(StringList & out, const char * setting)
    {
        out.clear();
        const std::string json = g_settings->GetString(setting);
        if (json.empty())
        {
            return;
        }
        JsonValue root;
        JsonReader reader;
        if (!reader.Parse(json.data(), json.data() + json.size(), root) || !root.isArray())
        {
            return;
        }
        LoadStringList(out, root);
    }
};

void LoaderSettingChanged(const char * setting, void * /*userData*/)
{
    for (const LoaderSetting & loaderSetting : settings)
    {
        if (loaderSetting.identifier == nullptr)
        {
            continue;
        }

        if (strcmp(loaderSetting.identifier, setting) != 0)
        {
            continue;
        }
        switch (loaderSetting.settingType)
        {
        case SettingType::BooleanValue:
            *loaderSetting.setting.boolValue = g_settings->GetBool(setting);
            break;
        case SettingType::IntegerValue:
            if (loaderSetting.setting.intValue != nullptr)
            {
                *loaderSetting.setting.intValue = g_settings->GetInt(setting);
            }
            break;
        case SettingType::StringValue:
            *loaderSetting.setting.stringValue = g_settings->GetString(setting);
            break;
        case SettingType::StringListValue:
            if (loaderSetting.setting.stringList != nullptr)
            {
                ParseStringListFromStore(*loaderSetting.setting.stringList, setting);
            }
            break;
        default:
            UNIMPLEMENTED();
        }
    }
}

void LanguageChanged(const char * /*setting*/, void * /*userData*/)
{
    loaderSettings.languageIndex = g_settings->GetInt(NXCoreSetting::SystemLanguageIndex);
}

void SetupLoaderSetting(void)
{
    for (const LoaderSetting & loaderSetting : settings)
    {
        switch (loaderSetting.settingType)
        {
        case SettingType::BooleanValue:
            *loaderSetting.setting.boolValue = loaderSetting.defaultValue.boolValue;
            break;
        case SettingType::IntegerValue:
            if (loaderSetting.setting.intValue != nullptr)
            {
                *loaderSetting.setting.intValue = loaderSetting.defaultValue.intValue;
            }
            break;
        case SettingType::StringValue:
            *loaderSetting.setting.stringValue = loaderSetting.defaultValue.stringValue;
            break;
        case SettingType::StringListValue:
            loaderSetting.setting.stringList->clear();
            break;
        case SettingType::TitleIdStringListMapValue:
            loaderSetting.setting.titleIdStringListMap->clear();
            break;
        default:
            UNIMPLEMENTED();
        }
    }

    JsonValue root;
    JsonReader reader;
    const std::string json = g_settings->GetSectionSettings("nxemu-loader");

    if (!json.empty() && reader.Parse(json.data(), json.data() + json.size(), root) && root.isObject())
    {
        for (const LoaderSetting & loaderSetting : settings)
        {
            if (loaderSetting.json_path == nullptr)
            {
                continue;
            }

            const JsonValue value = JsonGetNestedValue(root, loaderSetting.json_path);
            switch (loaderSetting.settingType)
            {
            case SettingType::BooleanValue:
                if (value.isBool())
                {
                    *loaderSetting.setting.boolValue = value.asBool();
                }
                break;
            case SettingType::IntegerValue:
                if (value.isInt() && loaderSetting.setting.intValue != nullptr)
                {
                    *loaderSetting.setting.intValue = static_cast<int>(value.asInt64());
                }
                break;
            case SettingType::StringValue:
                if (value.isString())
                {
                    *loaderSetting.setting.stringValue = value.asString();
                }
                break;
            case SettingType::StringListValue:
                LoadStringList(*loaderSetting.setting.stringList, value);
                break;
            case SettingType::TitleIdStringListMapValue:
                LoadTitleIdStringListMap(*loaderSetting.setting.titleIdStringListMap, value);
                break;
            default:
                UNIMPLEMENTED();
            }
        }
    }

    for (const LoaderSetting & loaderSetting : settings)
    {
        if (loaderSetting.identifier == nullptr)
        {
            continue;
        }

        switch (loaderSetting.settingType)
        {
        case SettingType::BooleanValue:
            g_settings->SetDefaultBool(loaderSetting.identifier, loaderSetting.defaultValue.boolValue);
            g_settings->SetBool(loaderSetting.identifier, *loaderSetting.setting.boolValue);
            break;
        case SettingType::IntegerValue:
            g_settings->SetDefaultInt(loaderSetting.identifier, loaderSetting.defaultValue.intValue);
            g_settings->SetInt(loaderSetting.identifier, loaderSetting.setting.intValue != nullptr ? *loaderSetting.setting.intValue : loaderSetting.defaultValue.intValue);
            break;
        case SettingType::StringValue:
            g_settings->SetDefaultString(loaderSetting.identifier, loaderSetting.defaultValue.stringValue);
            g_settings->SetString(loaderSetting.identifier, loaderSetting.setting.stringValue->c_str());
            break;
        case SettingType::StringListValue:
            g_settings->SetDefaultString(loaderSetting.identifier, "[]");
            g_settings->SetString(loaderSetting.identifier, SerializeStringList(*loaderSetting.setting.stringList).c_str());
            break;
        default:
            UNIMPLEMENTED();
        }
    }

    CleanupLoaderSetting();
    for (const LoaderSetting & loaderSetting : settings)
    {
        if (loaderSetting.identifier == nullptr)
        {
            continue;
        }
        g_settings->SetDebugSetting(loaderSetting.identifier, loaderSetting.debugSetting);
        g_settings->RegisterCallback(loaderSetting.identifier, LoaderSettingChanged, nullptr);
        if (IsLockedToDefault(loaderSetting))
        {
            LoaderSettingChanged(loaderSetting.identifier, nullptr);
        }
    }
    LanguageChanged(nullptr, nullptr);
    g_settings->RegisterCallback(NXCoreSetting::SystemLanguageIndex, LanguageChanged, nullptr);
}

void CleanupLoaderSetting(void)
{
    g_settings->UnregisterCallback(NXCoreSetting::SystemLanguageIndex, LanguageChanged, nullptr);
    for (const LoaderSetting & loaderSetting : settings)
    {
        if (loaderSetting.identifier == nullptr)
        {
            continue;
        }
        g_settings->UnregisterCallback(loaderSetting.identifier, LoaderSettingChanged, nullptr);
    }
}

void SaveLoaderSettings(void)
{
    JsonValue root;
    JsonValue saved;
    JsonReader reader;
    const std::string savedJson = g_settings->GetSectionSettings("nxemu-loader");
    const bool hasSaved = !savedJson.empty() && reader.Parse(savedJson.data(), savedJson.data() + savedJson.size(), saved) && saved.isObject();

    for (const LoaderSetting & loaderSetting : settings)
    {
        if (IsLockedToDefault(loaderSetting))
        {
            const JsonValue savedValue = hasSaved ? JsonGetNestedValue(saved, loaderSetting.json_path) : JsonValue();
            if (!savedValue.isNull())
            {
                JsonSetNestedValue(root, loaderSetting.json_path, savedValue);
            }
            continue;
        }
        switch (loaderSetting.settingType)
        {
        case SettingType::BooleanValue:
            if (loaderSetting.json_path != nullptr &&
                *loaderSetting.setting.boolValue != loaderSetting.defaultValue.boolValue)
            {
                JsonSetNestedValue(root, loaderSetting.json_path, *loaderSetting.setting.boolValue != 0);
            }
            break;
        case SettingType::IntegerValue:
            if (loaderSetting.json_path != nullptr && loaderSetting.setting.intValue != nullptr &&
                *loaderSetting.setting.intValue != loaderSetting.defaultValue.intValue)
            {
                JsonSetNestedValue(root, loaderSetting.json_path, *loaderSetting.setting.intValue);
            }
            break;
        case SettingType::StringValue:
            if (loaderSetting.json_path != nullptr && *loaderSetting.setting.stringValue != loaderSetting.defaultValue.stringValue)
            {
                JsonSetNestedValue(root, loaderSetting.json_path, *loaderSetting.setting.stringValue);
            }
            break;
        case SettingType::StringListValue:
            if (loaderSetting.json_path != nullptr && !loaderSetting.setting.stringList->empty())
            {
                JsonValue jsonList(JsonValueType::Array);
                for (const std::string & item : *loaderSetting.setting.stringList)
                {
                    jsonList.Append(JsonValue(item));
                }
                JsonSetNestedValue(root, loaderSetting.json_path, std::move(jsonList));
            }
            break;
        case SettingType::TitleIdStringListMapValue:
        {
            JsonValue value = SaveTitleIdStringListMap(*loaderSetting.setting.titleIdStringListMap);
            if (!value.GetMemberNames().empty())
            {
                JsonSetNestedValue(root, loaderSetting.json_path, value);
            }
            break;
        }
        default:
            UNIMPLEMENTED();
        }
    }
    g_settings->SetSectionSettings("nxemu-loader", root.isNull() ? "" : JsonStyledWriter().write(root).c_str());
}

void SetLoaderAddOns(uint64_t program_id, std::vector<std::string> disabled, std::vector<std::string> enabled)
{
    for (auto [addons, names] : {std::pair{&loaderSettings.disabled_addons, &disabled}, std::pair{&loaderSettings.enabled_addons, &enabled}})
    {
        if (names->empty())
        {
            addons->erase(program_id);
        }
        else
        {
            (*addons)[program_id] = std::move(*names);
        }
    }
    SaveLoaderSettings();
}

void SetLoaderAddOnParams(uint64_t program_id, std::vector<std::string> params)
{
    if (params.empty())
    {
        loaderSettings.addon_params.erase(program_id);
    }
    else
    {
        loaderSettings.addon_params[program_id] = std::move(params);
    }
    SaveLoaderSettings();
}

void SetLoaderCheatDisabled(uint64_t program_id, const std::string & key, bool disabled)
{
    std::vector<std::string> & names = loaderSettings.disabled_cheats[program_id];
    const std::vector<std::string>::iterator itr = std::find(names.begin(), names.end(), key);
    if (disabled == (itr != names.end()))
    {
        if (names.empty())
        {
            loaderSettings.disabled_cheats.erase(program_id);
        }
        return;
    }
    if (disabled)
    {
        names.push_back(key);
    }
    else
    {
        names.erase(itr);
        if (names.empty())
        {
            loaderSettings.disabled_cheats.erase(program_id);
        }
    }
    SaveLoaderSettings();
}

LoaderSetting::LoaderSetting(const char * id, const char * path, bool * val, bool defaultValue_, bool debugSetting_) :
    identifier(id),
    json_path(path),
    settingType(SettingType::BooleanValue),
    debugSetting(debugSetting_)
{
    setting.boolValue = val;
    defaultValue.boolValue = defaultValue_;
}

LoaderSetting::LoaderSetting(const char * id, const char * path, int * val, int defaultValue_) :
    identifier(id),
    json_path(path),
    settingType(SettingType::IntegerValue)
{
    setting.intValue = val;
    defaultValue.intValue = defaultValue_;
}

LoaderSetting::LoaderSetting(const char * id, const char * path, std::string * val, const char * defaultValue_) :
    identifier(id),
    json_path(path),
    settingType(SettingType::StringValue)
{
    setting.stringValue = val;
    defaultValue.stringValue = defaultValue_;
}

LoaderSetting::LoaderSetting(const char * id, const char * path, StringList * val) :
    identifier(id),
    json_path(path),
    settingType(SettingType::StringListValue)
{
    setting.stringList = val;
}

LoaderSetting::LoaderSetting(const char * path, TitleIdStringListMap * val) :
    identifier(nullptr),
    json_path(path),
    settingType(SettingType::TitleIdStringListMapValue)
{
    setting.titleIdStringListMap = val;
}
