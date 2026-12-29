#include "logging.h"
#include "settings/core_settings.h"
#include "settings/identifiers.h"
#include "settings/settings.h"
#include <module_common/log.h>
#include <mutex>
#include <nxemu-core/logging/backend.h>
#include <string.h>
#include <string>

#ifdef WIN32
extern "C" __declspec(dllimport) int __stdcall AllocConsole(void);
extern "C" __declspec(dllimport) void * __stdcall GetConsoleWindow(void);
extern "C" __declspec(dllimport) int __stdcall ShowWindow(void*, int);

namespace
{
bool g_ownedLogConsole = false;
}
#endif

namespace
{

std::mutex g_filterMutex;
std::string g_filterSetting;

// A module's LogFilter callback can run before the core's, so whichever asks first applies it.
// The setting replaces a filter from the command line only once it changes.
void ApplyFilterSetting()
{
    std::lock_guard<std::mutex> lock(g_filterMutex);
    const char * filter = SettingsStore::GetInstance().GetString(NXCoreSetting::LogFilter);
    if (g_filterSetting != filter)
    {
        g_filterSetting = filter;
        Common::Log::ResetFilter(filter);
    }
}

class ModuleLogger :
    public IModuleLogger
{
public:
    void Log(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_num, const char * function, const char * message) override
    {
        Common::Log::LogMessage(log_class, log_level, filename, line_num, function, message);
    }

    LogLevel ClassLevel(LogClass log_class) override
    {
        ApplyFilterSetting();
        return Common::Log::GetClassLevel(log_class);
    }
};

ModuleLogger g_moduleLogger;

} // namespace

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

void LoggingSettingChanged(const char * setting, void * /*userData*/)
{
    if (strcmp(setting, NXCoreSetting::ShowLogConsole) == 0)
    {
        UpdateLogConsole();
    }
    if (strcmp(setting, NXCoreSetting::LogFilter) == 0)
    {
        ApplyFilterSetting();
    }
}

void LoggingSetup(const char * logFile, const char * logFilter)
{
    SettingsStore & settingsStore = SettingsStore::GetInstance();
    settingsStore.RegisterCallback(NXCoreSetting::LogFilter, LoggingSettingChanged, nullptr);
    settingsStore.RegisterCallback(NXCoreSetting::ShowLogConsole, LoggingSettingChanged, nullptr);

    g_filterSetting = settingsStore.GetString(NXCoreSetting::LogFilter);
    const char * effectiveFilter = (logFilter != nullptr && logFilter[0] != '\0')
                                       ? logFilter
                                       : g_filterSetting.c_str();
    Common::Log::Initialize(effectiveFilter, logFile);
    Common::Log::Start();
    UpdateLogConsole();
}

void LoggingShutdown(void)
{
    Common::Log::Stop();
}

IModuleLogger * LoggingModuleLogger()
{
    return &g_moduleLogger;
}