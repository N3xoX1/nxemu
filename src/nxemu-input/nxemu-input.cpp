#include "input_manager.h"
#include "input_settings.h"
#include <cstring>
#include <memory>
#include <nxemu-core/settings/identifiers.h>
#include <stdio.h>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/logging/backend.h>
#ifdef ANDROID
#include <yuzu_common/android/java_bridge.h>
#include <yuzu_common/fs/fs_android.h>
#endif

std::unique_ptr<InputManager> g_inputManager;
IModuleNotification * g_notify = nullptr;
IModuleSettings * g_settings = nullptr;

void LoggingSettingChanged(const char * setting, void * /*userData*/)
{
    if (strcmp(setting, NXCoreSetting::LogFilter) == 0)
    {
        Common::Log::ResetFilter(g_settings->GetString(NXCoreSetting::LogFilter));
    }
}

void CALL GetModuleInfo(MODULE_INFO * info)
{
    info->version = MODULE_INPUT_SPECS_VERSION;
    info->type = MODULE_TYPE_INPUT;
#ifdef _DEBUG
    sprintf(info->name, "NxEmu Input Plugin (Debug)");
#else
    sprintf(info->name, "NxEmu Input Plugin");
#endif
}

int CALL ModuleInitialize(ModuleInterfaces & interfaces)
{
    g_notify = interfaces.notification;
    g_settings = interfaces.settings;

    if (g_notify == nullptr || g_settings == nullptr || interfaces.logger == nullptr)
    {
        return -1;
    }
    Common::FS::SetAppDirectory(std::string(g_settings->GetString(NXCoreSetting::AppDirectory)));
    Common::Log::Initialize(interfaces.logger, g_settings->GetString(NXCoreSetting::LogFilter));
    g_settings->RegisterCallback(NXCoreSetting::LogFilter, LoggingSettingChanged, nullptr);
#ifdef ANDROID
    SetJavaVM((JavaVM *)interfaces.java_vm);
    Common::FS::Android::RegisterModuleFsCallbacks((JavaVM *)interfaces.java_vm, interfaces.native_library_class);
#endif
    return 0;
}

void CALL ModuleCleanup()
{
    if (g_inputManager)
    {
        g_inputManager.reset();
        CleanupInputSettings();
    }
    if (g_settings != nullptr)
    {
        g_settings->UnregisterCallback(NXCoreSetting::LogFilter, LoggingSettingChanged, nullptr);
    }
    g_settings = nullptr;
    g_notify = nullptr;
}

void CALL EmulationStarting()
{
}

void CALL EmulationStopping(bool /*wait*/)
{
}

EXPORT void CALL FlushSettings()
{
    SaveInputSettings();
}

IInput * CALL CreateInput(ISystemModules & modules)
{
    if (g_notify == nullptr)
    {
        return nullptr;
    }
    if (g_inputManager.get() != nullptr)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return nullptr;
    }
    SetupInputSettings();
    g_inputManager = std::make_unique<InputManager>(modules);
    return g_inputManager.get();
}

void CALL DestroyInput(IInput * input)
{
    if (input == nullptr || g_inputManager.get() != input)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return;
    }
    g_inputManager.reset();
    CleanupInputSettings();
}

#ifdef _WIN32
extern "C" int __stdcall DllMain(void * /*hinst*/, unsigned long /*fdwReason*/, void * /*lpReserved*/)
{
    return true;
}
#endif
