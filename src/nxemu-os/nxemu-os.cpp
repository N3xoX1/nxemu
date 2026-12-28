#include "os_manager.h"
#include "os_settings.h"
#include <memory>
#include <module_common/module_setup.h>
#include <stdio.h>

std::unique_ptr<OSManager> g_osManager;
IModuleNotification * g_notify = nullptr;
IModuleSettings * g_settings = nullptr;

/*
Function: GetModuleInfo
Purpose: Fills the MODULE_INFO structure with information about the DLL.
Input: A pointer to a MODULE_INFO structure to be populated.
Output: none
*/
void CALL GetModuleInfo(MODULE_INFO * info)
{
    info->version = MODULE_OPERATING_SYSTEM_SPECS_VERSION;
    info->type = MODULE_TYPE_OPERATING_SYSTEM;
#ifdef _DEBUG
    sprintf(info->name, "NxEmu Operating System Plugin (Debug)");
#else
    sprintf(info->name, "NxEmu Operating System Plugin");
#endif
}

/*
Function: ModuleInitialize
Purpose: Initializes the module for global use.
Input: None
Output: Returns 0 on success
*/
int CALL ModuleInitialize(ModuleInterfaces & interfaces)
{
    if (!Common::SetupModule(interfaces))
    {
        return -1;
    }
    g_notify = interfaces.notification;
    g_settings = interfaces.settings;
    return 0;
}

/*
Function: ModuleCleanup
Purpose: Cleans up global resources used by the module.
Input: None
Output: None
*/
void CALL ModuleCleanup()
{
    if (g_osManager)
    {
        g_osManager->ShutdownMainProcess();
    }
    if (g_settings != nullptr)
    {
        CleanupOsSetting();
    }
    Common::CleanupModule();
    g_settings = nullptr;
    g_notify = nullptr;
}

void CALL SystemReady(IFunctionHooks & functionHooks)
{
    g_osManager->SystemReady(functionHooks);
}

/*
Function: EmulationStarting
Purpose: Called when emulation is starting
Input: None.
Output: None.
*/
void CALL EmulationStarting()
{
    g_osManager->EmulationStarting();
}

/*
Function: EmulationStopping
Purpose: Called when emulation is stopping
Input: None
Output: None
*/
void CALL EmulationStopping(bool wait)
{
    g_osManager->EmulationStopping(wait);
}

EXPORT void CALL PrepareEmulationStopping()
{
    if (g_osManager)
    {
        g_osManager->NotifyApplicationBackgroundedBeforeShutdown();
    }
}

/*
Function: FlushSettings
Purpose: Called when emulation is saving settings
Input: None
Output: None
*/
EXPORT void CALL FlushSettings()
{
    SaveOsSettings();
}

IOperatingSystem * CALL CreateOperatingSystem(ISystemModules & modules)
{
    if (g_osManager.get() != nullptr)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return nullptr;
    }
    // Core::System allocates device memory during construction. Load its size first,
    // so the memory is ready when the video module creates Host1x.
    SetupOsSetting();
    g_osManager = std::make_unique<OSManager>(modules);
    return g_osManager.get();
}

void CALL DestroyOperatingSystem(IOperatingSystem * operatingSystem)
{
    if (operatingSystem == nullptr || g_osManager.get() != operatingSystem)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return;
    }
    CleanupOsSetting();
    g_osManager = nullptr;
}

#ifdef _WIN32
extern "C" int __stdcall DllMain(void * /*hinst*/, unsigned long /*fdwReason*/, void * /*lpReserved*/)
{
    return true;
}
#endif
