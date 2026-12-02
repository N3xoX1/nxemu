#pragma once
#include <nxemu-module-spec/base.h>
#include <common/json.h>
#include <functional>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

class SettingsStore
{
    struct CallbackInfo
    {
        SettingChangeCallback callback;
        void * userData;
    };

    typedef std::unordered_map<std::string, std::string> SettingsMapString;
    typedef std::unordered_map<std::string, bool> SettingsMapBool;
    typedef std::unordered_map<std::string, int32_t> SettingsMapInt;
    typedef std::unordered_map<std::string, float> SettingsMapFloat;
    typedef std::vector<CallbackInfo> NotificationCallbacks;
    typedef std::unordered_map<std::string, NotificationCallbacks> NotificationMap;

public:
    SettingsStore();

    bool Initialize(const char * configPath, const char * baseDirectory);
    const char * GetConfigFile(void) const;

    JsonValue GetSettings(const char * section) const;
    void SetSettings(const char * section, JsonValue & json);
    JsonValue GetGameSettings(const char * section) const;
    void SetGameSettings(const char * section, JsonValue & json);
    JsonValue GetGameDefaults(const char * section) const;
    void SetTitleDefaults(JsonValue titleDefaults);

    void SetCliOverride(const char * section, const char * keyPath, const JsonValue & value);
    void ClearCliOverrides(void);
    bool HasCliOverrides(void) const;

    const char * GetDefaultString(const char * setting) const;
    bool GetDefaultBool(const char * setting) const;
    int GetDefaultInt(const char * setting) const;
    float GetDefaultFloat(const char * setting) const;
    const char * GetString(const char * setting) const;
    bool GetBool(const char * setting) const;
    bool GetChanged(const char * setting) const;
    int32_t GetInt(const char * setting) const;
    float GetFloat(const char * setting) const;
    const char * GetStoredString(const char * setting) const;
    bool GetStoredBool(const char * setting) const;
    int32_t GetStoredInt(const char * setting) const;
    void SetDefaultString(const char * setting, const char * value);
    void SetDefaultBool(const char * setting, bool value);
    void SetDefaultInt(const char * setting, const int32_t value);
    void SetDefaultFloat(const char * setting, const float value);
    void SetString(const char * setting, const char * value);
    void SetBool(const char * setting, bool value);
    void SetInt(const char * setting, int32_t value);
    void SetFloat(const char * setting, float value);
    void SetChanged(const char * setting, bool changed);

    void Save(void);

    void SetDebugSetting(const char * setting, bool debug);
    bool IsDebugSetting(const char * setting) const;
    void SetDebugSettingsEnabled(bool enabled);
    bool DebugSettingsEnabled(void) const;
    void NotifyDebugSettings(void);

    void RegisterCallback(const std::string & setting, SettingChangeCallback callback, void * userData);
    void UnregisterCallback(const std::string & setting, SettingChangeCallback callback, void * userData);

    static SettingsStore& GetInstance();
    static void CleanUp();

private:
    void NotifyChange(const char * setting);
    void LoadGameSettings(void);
    static void GameTitleIdChanged(const char * setting, void * userData);
    bool IsDebugSettingLocked(const char * setting) const;
    const char * LookupDefaultString(const char * setting) const;
    bool LookupDefaultBool(const char * setting) const;
    int32_t LookupDefaultInt(const char * setting) const;
    float LookupDefaultFloat(const char * setting) const;

    mutable std::mutex m_mutex;
    SettingsMapString m_settingsString;
    SettingsMapBool m_settingsBool;
    SettingsMapInt m_settingsInt;
    SettingsMapFloat m_settingsFloat;
    SettingsMapString m_settingsDefaultString;
    SettingsMapBool m_settingsDefaultBool;
    SettingsMapInt m_settingsDefaultInt;
    SettingsMapFloat m_settingsDefaultFloat;
    SettingsMapBool m_settingsChanged;
    NotificationMap m_notification;
    std::unordered_set<std::string> m_debugSettings;
    std::atomic<bool> m_debugSettingsEnabled = false;

    static std::unique_ptr<SettingsStore> s_instance;
    std::string m_configPath;
    JsonValue m_details;
    std::string m_gameFile;
    JsonValue m_gameDetails;
    JsonValue m_titleDefaults;
    JsonValue m_gameDefaults;
    JsonValue m_cliOverrides;
    bool m_gameReadable = true;
};
