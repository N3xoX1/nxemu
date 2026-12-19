#include "yuzu_common/module_setup.h"
#include "yuzu_common/common_funcs.h"
#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/logging/backend.h"
#include <common/asserts.h>
#include <cstdio>
#include <cstring>
#include <nxemu-core/settings/identifiers.h>
#include <stdexcept>
#include <string>
#ifdef ANDROID
#include "yuzu_common/android/java_bridge.h"
#include "yuzu_common/fs/fs_android.h"
#endif

namespace
{

IModuleNotification * g_moduleNotification = nullptr;
IModuleSettings * g_moduleSettings = nullptr;

void LogFilterChanged(const char * setting, void * /*userData*/)
{
    if (strcmp(setting, NXCoreSetting::LogFilter) == 0)
    {
        Common::Log::ResetFilter(g_moduleSettings->GetString(NXCoreSetting::LogFilter));
    }
}

} // namespace

namespace Common
{

bool SetupModule(const ModuleInterfaces & interfaces)
{
    if (interfaces.notification == nullptr || interfaces.settings == nullptr || interfaces.logger == nullptr)
    {
        return false;
    }
    g_moduleNotification = interfaces.notification;
    g_moduleSettings = interfaces.settings;

    FS::SetAppDirectory(std::string(g_moduleSettings->GetString(NXCoreSetting::AppDirectory)));
    Log::Initialize(interfaces.logger, g_moduleSettings->GetString(NXCoreSetting::LogFilter));
    g_moduleSettings->RegisterCallback(NXCoreSetting::LogFilter, LogFilterChanged, nullptr);
#ifdef ANDROID
    SetJavaVM((JavaVM *)interfaces.java_vm);
    FS::Android::RegisterModuleFsCallbacks((JavaVM *)interfaces.java_vm, interfaces.native_library_class);
#endif
    return true;
}

void CleanupModule()
{
    if (g_moduleSettings != nullptr)
    {
        g_moduleSettings->UnregisterCallback(NXCoreSetting::LogFilter, LogFilterChanged, nullptr);
    }
    g_moduleSettings = nullptr;
    g_moduleNotification = nullptr;
}

} // namespace Common

void assert_fail_impl(const char * file, uint32_t line, const char * function, const char * message)
{
    if (g_moduleNotification != nullptr)
    {
        g_moduleNotification->AssertFailed(file, line, function, message);
    }
    else
    {
        std::fprintf(stderr, "Assertion Failed! %s:%u: %s\n", file, line, message);
    }
}

[[noreturn]] void unreachable_impl(const char * file, uint32_t line, const char * function, const char * message)
{
    if (g_moduleNotification != nullptr)
    {
        g_moduleNotification->UnreachableCode(file, line, function, message);
    }
    else
    {
        std::fprintf(stderr, "Unreachable code! %s:%u: %s\n", file, line, message);
    }
    Crash();
    throw std::runtime_error("Unreachable code");
}
