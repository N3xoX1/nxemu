#include "input_manager.h"
#include "input_settings.h"
#include <memory>
#include <module_common/module_setup.h>
#include <stdio.h>

std::unique_ptr<InputManager> g_inputManager;
IModuleNotification * g_notify = nullptr;
IModuleSettings * g_settings = nullptr;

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
    if (!Common::SetupModule(interfaces))
    {
        return -1;
    }
    g_notify = interfaces.notification;
    g_settings = interfaces.settings;
    return 0;
}

void CALL ModuleCleanup()
{
    if (g_inputManager)
    {
        g_inputManager.reset();
        CleanupInputSettings();
    }
    Common::CleanupModule();
    g_settings = nullptr;
    g_notify = nullptr;
}

void CALL SystemReady(IFunctionHooks & /*functionHooks*/)
{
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
