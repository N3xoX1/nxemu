#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
#include "nxemu-module-spec/base.h"
#include "nxemu-core/settings/identifiers.h"
#include "nxemu-core/settings/module_setting_table.h"
#include "nxemu-cpu/cpu_settings.h"
#include "nxemu-cpu/cpu_settings_identifiers.h"

struct TestSettings final : IModuleSettings {
    struct Callback { std::string id; SettingChangeCallback call; void* user; };
    std::map<std::string, bool> bools;
    std::map<std::string, int32_t> ints;
    std::map<std::string, std::string> strings, sections, gameSections, gameDefaults;
    std::vector<Callback> callbacks;
    bool debug = true;
    const char* GetString(const char* id) const override { auto it = strings.find(id); return it != strings.end() ? it->second.c_str() : ""; }
    bool GetBool(const char* id) const override { auto it = bools.find(id); return it != bools.end() && it->second; }
    int32_t GetInt(const char* id) const override { auto it = ints.find(id); return it != ints.end() ? it->second : 0; }
    float GetFloat(const char*) const override { return 0; }
    void Notify(const char* id) { auto copy = callbacks; for (const auto& c : copy) if (c.id == id) c.call(id, c.user); }
    void SetString(const char* id, const char* v) override { strings[id] = v; Notify(id); }
    void SetBool(const char* id, bool value) override { bools[id] = value; Notify(id); }
    void SetInt(const char* id, int32_t value) override { ints[id] = value; Notify(id); }
    void SetFloat(const char*, float) override {}
    void SetDefaultBool(const char*, bool) override {}
    void SetDefaultInt(const char*, int) override {}
    void SetDefaultFloat(const char*, float) override {}
    void SetDefaultString(const char*, const char*) override {}
    const char* GetSectionSettings(const char* s) const override { auto it = sections.find(s); return it != sections.end() ? it->second.c_str() : ""; }
    void SetSectionSettings(const char* s, const char* j) override { sections[s] = j; }
    void RegisterCallback(const char* id, SettingChangeCallback call, void* user) override { callbacks.push_back({id, call, user}); }
    void UnregisterCallback(const char* id, SettingChangeCallback call, void* user) override {
        std::erase_if(callbacks, [&](const auto& c) { return c.id == id && c.call == call && c.user == user; });
    }
    void SetDebugSetting(const char*, bool) override {}
    bool DebugSettingsEnabled() const override { return debug; }
    const char* GetGameSectionSettings(const char* s) const override { auto it = gameSections.find(s); return it != gameSections.end() ? it->second.c_str() : ""; }
    void SetGameSectionSettings(const char* s, const char* j) override { gameSections[s] = j; }
    const char* GetGameSectionDefaults(const char* s) const override { auto it = gameDefaults.find(s); return it != gameDefaults.end() ? it->second.c_str() : ""; }
} settings;
IModuleSettings* g_settings = &settings;
int failures = 0;
void Check(bool value, const char* label) { std::printf("%s %s\n", value ? "PASS" : "FAIL", label); failures += !value; }
int Acc(const char* id) { return settings.GetInt(id); }
const int Auto = (int)CpuAccuracy::Auto, Accurate = (int)CpuAccuracy::Accurate, Unsafe = (int)CpuAccuracy::Unsafe, Paranoid = (int)CpuAccuracy::Paranoid;

namespace DebugLockTest {
struct Setting {
    const char* identifier;
    const char* json_section;
    const char* json_key;
    int* value;
    int defaultValue;
    bool debugSetting;
    const char* fallback;
    bool gameValue = false;
};
int sysVal = 0, gameVal = 0;
Setting table[] = {
    {"test:sys", "test", "val", &sysVal, 0, true, nullptr},
    {"test:game", "test", "val", &gameVal, 0, true, "test:sys"},
};
StoreKind StoreKindOf(const Setting&) { return StoreKind::Int; }
bool IsPersisted(const Setting&) { return true; }
JsonValue JsonSettingValue(const Setting& s, const JsonValue& root) {
    const JsonValue* sec = root.Find(s.json_section);
    const JsonValue* val = sec ? sec->Find(s.json_key) : nullptr;
    return val ? *val : JsonValue();
}
void LoadStoreSetting(const Setting& s, const char* id) { *s.value = g_settings->GetInt(id); }
void ApplyDefault(const Setting& s) { *s.value = s.defaultValue; }
void ReadJsonSetting(const Setting& s, const JsonValue& root) {
    const JsonValue v = JsonSettingValue(s, root);
    if (v.isInt()) *s.value = static_cast<int>(v.asInt64());
}
void StoreSetting(const Setting& s) {
    g_settings->SetDefaultInt(s.identifier, s.defaultValue);
    g_settings->SetInt(s.identifier, *s.value);
}
void KeepSavedSetting(const Setting& s, const JsonValue& saved, JsonValue& out) {
    const JsonValue v = JsonSettingValue(s, saved);
    if (!v.isNull()) out[s.json_section][s.json_key] = v;
}
void InheritFallback(Setting& s, const Setting& parent) {
    s.debugSetting = parent.debugSetting;
    s.defaultValue = parent.defaultValue;
}
void WriteJsonSetting(const Setting& s, JsonValue& out, bool always) {
    if (always || *s.value != s.defaultValue) out[s.json_section][s.json_key] = JsonValue(*s.value);
}
void OnChanged(const char* id, void*) { ModuleSettingTable::SettingChanged(table, "test-debug", id); }
void OnGameChanged(const char*, void*) { ModuleSettingTable::LoadGameSettings(table, "test-debug"); }
void Run() {
    ModuleSettingTable::SetupSettings(table, "test-debug", OnChanged, OnGameChanged);
    settings.SetString(NXCoreSetting::GameTitleId, "0100000000000099");
    settings.SetInt("test:game", 2);
    settings.debug = false;
    settings.SetBool(NXCoreSetting::DebugSettingsEnabled, false);
    Check(Acc("test:game") == 0, "debug-locked: game JSON ignored on reload");
    settings.gameSections["test-debug"] = "{\"test\":{\"val\":3}}";
    ModuleSettingTable::SaveSettings(table, "test-debug");
    Check(settings.gameSections["test-debug"].find("3") != std::string::npos, "debug-locked: saved game value kept");

    settings.debug = true;
    settings.SetBool(NXCoreSetting::DebugSettingsEnabled, true);
    settings.gameDefaults["test-debug"] = "{\"test\":{\"val\":2}}";
    settings.SetString(NXCoreSetting::GameTitleId, "0100000000000098");
    settings.SetInt("test:game", 1);
    ModuleSettingTable::SaveSettings(table, "test-debug");
    settings.debug = false;
    settings.SetBool(NXCoreSetting::DebugSettingsEnabled, false);
    Check(Acc("test:game") == 2, "debug-locked: title default applies, game value ignored");

    settings.debug = true;
    settings.SetString(NXCoreSetting::GameTitleId, "");
    settings.gameSections["test-debug"] = "";
    settings.gameDefaults["test-debug"] = "";
    settings.SetBool(NXCoreSetting::DebugSettingsEnabled, true);
    ModuleSettingTable::CleanupSettings(table, OnChanged, OnGameChanged);
}
} // namespace DebugLockTest

int main() {
    settings.sections["nxemu-cpu"] = "{\"cpu\":{\"cpu_accuracy\":\"Accurate\"}}";
    SetupCpuSetting();
    Check(Acc(NXCpuSetting::SystemCpuAccuracy) == Accurate, "system value read from config");
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Accurate, "game follows system with no title");
    Check(cpuSettings.cpu_accuracy == CpuAccuracy::Accurate, "runtime field holds game value");
    settings.SetInt(NXCpuSetting::SystemCpuAccuracy, Unsafe);
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Unsafe, "system change copies to game when not overridden");
    Check(cpuSettings.global_cpu_accuracy == CpuAccuracy::Unsafe && cpuSettings.cpu_accuracy == CpuAccuracy::Unsafe, "both fields updated");

    settings.gameSections["nxemu-cpu"] = "{\"cpu\":{\"cpu_accuracy\":\"Paranoid\"}}";
    settings.SetString(NXCoreSetting::GameTitleId, "0100000000000001");
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Paranoid, "title change loads game override");
    Check(cpuSettings.cpu_accuracy == CpuAccuracy::Paranoid, "runtime field uses override");
    settings.SetInt(NXCpuSetting::SystemCpuAccuracy, Accurate);
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Paranoid, "override survives system change");

    SaveCpuSettings();
    Check(settings.gameSections["nxemu-cpu"].find("Paranoid") != std::string::npos, "override saved to game section");
    Check(settings.sections["nxemu-cpu"].find("Accurate") != std::string::npos, "system value saved to global section");
    Check(settings.sections["nxemu-cpu"].find("Paranoid") == std::string::npos, "override not written to global section");

    settings.SetInt(NXCpuSetting::GameCpuAccuracy, Accurate);
    SaveCpuSettings();
    Check(settings.gameSections["nxemu-cpu"].empty(), "game value equal to system is not stored");
    settings.SetInt(NXCpuSetting::SystemCpuAccuracy, Auto);
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Auto, "inherited again: follows system");

    settings.SetString(NXCoreSetting::GameTitleId, "");
    settings.gameSections["nxemu-cpu"] = "";
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Acc(NXCpuSetting::SystemCpuAccuracy), "title cleared: game equals system");

    settings.gameDefaults["nxemu-cpu"] = "{\"cpu\":{\"cpu_accuracy\":\"Unsafe\"}}";
    settings.SetString(NXCoreSetting::GameTitleId, "0100000000000002");
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Unsafe, "title default applies without a game value");
    settings.SetInt(NXCpuSetting::SystemCpuAccuracy, Accurate);
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Unsafe, "title default survives system change");
    SaveCpuSettings();
    Check(settings.gameSections["nxemu-cpu"].empty(), "title default not saved as the player's");
    settings.SetInt(NXCpuSetting::GameCpuAccuracy, Paranoid);
    SaveCpuSettings();
    Check(settings.gameSections["nxemu-cpu"].find("Paranoid") != std::string::npos, "other choice saved over the title default");
    settings.SetInt(NXCpuSetting::GameCpuAccuracy, Accurate);
    settings.SetInt(NXCpuSetting::SystemCpuAccuracy, Auto);
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Accurate, "system value chosen over the title default survives system change");
    SaveCpuSettings();
    Check(settings.gameSections["nxemu-cpu"].find("Accurate") != std::string::npos, "system value chosen over the title default is saved");
    settings.gameSections["nxemu-cpu"] = "";
    settings.gameDefaults["nxemu-cpu"] = "";
    settings.SetString(NXCoreSetting::GameTitleId, "");
    Check(Acc(NXCpuSetting::GameCpuAccuracy) == Acc(NXCpuSetting::SystemCpuAccuracy), "no title: no title default");

    CleanupCpuSetting();
    DebugLockTest::Run();
    Check(settings.callbacks.empty(), "all callbacks unregistered");
    return failures != 0;
}
