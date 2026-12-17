#include "logging.h"
#include "settings/core_settings.h"
#include "settings/identifiers.h"
#include "settings/settings.h"
#include <string.h>
#include <yuzu_common/common_funcs.h>
#include <yuzu_common/logging/backend.h>

#ifdef WIN32
extern "C" __declspec(dllimport) int __stdcall AllocConsole(void);
extern "C" __declspec(dllimport) void * __stdcall GetConsoleWindow(void);
extern "C" __declspec(dllimport) int __stdcall ShowWindow(void*, int);

namespace
{
bool g_ownedLogConsole = false;
}
#endif

void UpdateLogConsole()
{
    Common::Log::SetColorConsoleBackendEnabled(coreSettings.ShowLogConsole);
#ifdef WIN32
    void * consoleWindow = GetConsoleWindow();
    if (coreSettings.ShowLogConsole)
    {
        if (consoleWindow != nullptr)
        {
            if (g_ownedLogConsole)
            {
                ShowWindow(consoleWindow, 5);
            }
        }
        else if (AllocConsole())
        {
            g_ownedLogConsole = true;
            FILE* fp;
            freopen_s(&fp, "CONOUT$", "w", stdout);
            freopen_s(&fp, "CONOUT$", "w", stderr);
            freopen_s(&fp, "CONIN$", "r", stdin);
        }
    }
    else if (g_ownedLogConsole && consoleWindow != nullptr)
    {
        ShowWindow(consoleWindow, 0);
    }
#endif
}

static void AssertFailed()
{
    if (SettingsStore::GetInstance().GetBool(NXCoreSetting::UseDebugAsserts))
    {
        Common::Log::Stop();
        Crash();
        Common::Log::Start();
    }
}

void LoggingSettingChanged(const char * setting, void * /*userData*/)
{
    if (strcmp(setting, NXCoreSetting::ShowLogConsole) == 0)
    {
        UpdateLogConsole();
    }
    if (strcmp(setting, NXCoreSetting::LogFilter) == 0)
    {
        SettingsStore& settingsStore = SettingsStore::GetInstance();
        Common::Log::ResetFilter(settingsStore.GetString(NXCoreSetting::LogFilter));
    }
}

void LoggingSetup(const char * logFile, const char * logFilter)
{
    SettingsStore & settingsStore = SettingsStore::GetInstance();
    settingsStore.RegisterCallback(NXCoreSetting::LogFilter, LoggingSettingChanged, nullptr);
    settingsStore.RegisterCallback(NXCoreSetting::ShowLogConsole, LoggingSettingChanged, nullptr);

    const char * effectiveFilter = (logFilter != nullptr && logFilter[0] != '\0')
                                       ? logFilter
                                       : settingsStore.GetString(NXCoreSetting::LogFilter);
    Common::Log::Initialize(nullptr, effectiveFilter, logFile);
    Common::Log::Start();
    Common::Log::SetAssertHandler(AssertFailed);
    UpdateLogConsole();
}

void LoggingShutdown(void)
{
    Common::Log::SetAssertHandler(nullptr);
    Common::Log::Stop();
}