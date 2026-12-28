#include "cpu_manager.h"
#include "cpu_settings.h"
#include "recompiler_log.h"
#include <memory>
#include <module_common/module_setup.h>
#include <stdio.h>

std::unique_ptr<CpuInterface> g_cpuInterface;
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
    info->version = MODULE_CPU_SPECS_VERSION;
    info->type = MODULE_TYPE_CPU;
#ifdef _DEBUG
    sprintf(info->name, "NxEmu Cpu Plugin (Debug)");
#else
    sprintf(info->name, "NxEmu Cpu Plugin");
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
    SetupCpuSetting();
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
    RecompilerLog::Close();
    if (g_settings != nullptr)
    {
        CleanupCpuSetting();
    }
    Common::CleanupModule();
    g_settings = nullptr;
    g_notify = nullptr;
}

void CALL SystemReady(IFunctionHooks & /*functionHooks*/)
{
}

/*
Function: EmulationStarting
Purpose: Called when emulation is starting
Input: None.
Output: None.
*/
void CALL EmulationStarting()
{
}

/*
Function: EmulationStopping
Purpose: Called when emulation is stopping
Input: None
Output: None
*/
void CALL EmulationStopping(bool wait)
{
}

/*
Function: FlushSettings
Purpose: Called when emulation is saving settings
Input: None
Output: None
*/
EXPORT void CALL FlushSettings()
{
    SaveCpuSettings();
}

ICpu * CALL CreateCpu(ISystemModules & modules)
{
    enum
    {
        NUM_CPU_CORES = 4,
    };
    
    if (g_cpuInterface.get() != nullptr)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return nullptr;
    }
    g_cpuInterface = std::make_unique<CpuInterface>(modules, NUM_CPU_CORES);
    return g_cpuInterface.get();
}

void CALL DestroyCpu(ICpu * Cpu)
{
    if (Cpu == nullptr || g_cpuInterface.get() != Cpu)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return;
    }
    g_cpuInterface = nullptr;
}

#ifdef _WIN32
extern "C" int __stdcall DllMain(void * /*hinst*/, unsigned long /*fdwReason*/, void * /*lpReserved*/)
{
    return true;
}
#endif
