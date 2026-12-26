// SPDX-License-Identifier: GPL-2.0-or-later
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <nxemu-core/modules/module_settings.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-loader/loader_settings.h>
#include <nxemu-loader/loader_settings_identifiers.h>

IModuleSettings * g_settings = nullptr;

namespace
{
void Check(bool ok, const char * msg)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::abort();
    }
}

void EnableDebugSettings(bool enabled)
{
    SettingsStore::GetInstance().SetDebugSettingsEnabled(enabled);
    SettingsStore::GetInstance().NotifyDebugSettings();
}

std::string Saved()
{
    SaveLoaderSettings();
    return g_settings->GetSectionSettings("nxemu-loader");
}

void RestartLoaderSettings()
{
    SetupLoaderSetting();
}
} // namespace

int main()
{
    ModuleSettings settings;
    g_settings = &settings;
    SettingsStore & store = SettingsStore::GetInstance();
    const std::filesystem::path directory = std::filesystem::temp_directory_path() /
        ("nxemu-find-nvn-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    Check(store.Initialize((directory / "config.json").string().c_str(), directory.string().c_str()), "isolated settings");

    EnableDebugSettings(false);
    SetupLoaderSetting();
    Check(loaderSettings.findNvnFunctions, "on by default");
    Check(store.IsDebugSetting(NXLoaderSetting::FindNvnFunctions), "a debug setting");
    Check(!store.IsDebugSetting(NXLoaderSetting::CheckForUpdatedFirmware), "the others are not");
    Check(Saved().find("FindNvnFunctions") == std::string::npos, "the default is not saved");

    EnableDebugSettings(true);
    store.SetBool(NXLoaderSetting::FindNvnFunctions, false);
    Check(!loaderSettings.findNvnFunctions, "off once changed");
    Check(Saved().find("FindNvnFunctions") != std::string::npos, "saved once changed");

    EnableDebugSettings(false);
    Check(loaderSettings.findNvnFunctions, "back on without the debug settings");
    store.SetBool(NXLoaderSetting::CheckForUpdatedFirmware, false);
    const std::string locked = Saved();
    Check(locked.find("FindNvnFunctions") != std::string::npos, "what was saved is kept without them");
    Check(locked.find("CheckForUpdatedFirmware") != std::string::npos, "the other settings are still saved");

    RestartLoaderSettings();
    Check(loaderSettings.findNvnFunctions, "a saved value does nothing without them");
    Check(Saved().find("FindNvnFunctions") != std::string::npos, "and is still kept");
    EnableDebugSettings(true);
    Check(!loaderSettings.findNvnFunctions, "the saved value is back with them");
    RestartLoaderSettings();
    Check(!loaderSettings.findNvnFunctions, "and is read at a start with them");

    CleanupLoaderSetting();
    std::filesystem::remove_all(directory);
    std::puts("find_nvn_setting: OK");
    return 0;
}
