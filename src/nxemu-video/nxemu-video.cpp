#include "video_manager.h"
#include "video_settings.h"
#include <memory>
#include <module_common/module_setup.h>
#include <nxemu-video/version.h>
#include <stdio.h>

std::unique_ptr<VideoManager> g_videoManager;
IModuleNotification * g_notify = nullptr;
IModuleSettings * g_settings = nullptr;
extern const char * const g_videoVersion = VER_FILE_VERSION_STR;
// Changes only with the code that makes the shaders; with every version where it is not known.
extern const char * const g_shaderRevision = SHADER_REVISION[0] != 0 && GIT_DIRTY[0] == 0 ? SHADER_REVISION : VER_FILE_VERSION_STR;

/*
Function: GetModuleInfo
Purpose: Fills the MODULE_INFO structure with information about the DLL.
Input: A pointer to a MODULE_INFO structure to be populated.
Output: none
*/
void CALL GetModuleInfo(MODULE_INFO * info)
{
    info->version = MODULE_VIDEO_SPECS_VERSION;
    info->type = MODULE_TYPE_VIDEO;
#ifdef _DEBUG
    sprintf(info->name, "NxEmu Video Plugin (Debug)");
#else
    sprintf(info->name, "NxEmu Video Plugin");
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
    if (g_settings != nullptr)
    {
        CleanupVideoSetting();
    }
    Common::CleanupModule();
    g_settings = nullptr;
    g_notify = nullptr;
}

void CALL SystemReady(IFunctionHooks & functionHooks)
{
    if (g_videoManager)
    {
        g_videoManager->SystemReady(functionHooks);
    }
}

/*
Function: EmulationStarting
Purpose: Called when emulation is starting
Input: None.
Output: None.
*/
void CALL EmulationStarting()
{
    if (g_videoManager)
    {
        g_videoManager->EmulationStarting();
    }
}

/*
Function: EmulationStopping
Purpose: Called when emulation is stopping
Input: None
Output: None
*/
void CALL EmulationStopping(bool wait)
{
    if (g_videoManager)
    {
        g_videoManager->EmulationStopping(wait);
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
    SaveVideoSettings();
}

// The async replayer must wait before overwriting memory containing queued commands.
EXPORT void CALL GpuCaptureWaitForSubmissions()
{
    if (g_videoManager)
    {
        g_videoManager->CaptureWaitForSubmissions();
    }
}

EXPORT bool CALL GpuCaptureCompositeAwaitsFences()
{
    return g_videoManager && g_videoManager->CaptureCompositeAwaitsFences();
}

/*
Function: GpuCaptureLoadState
Purpose: GPU capture replay: loads a SyncpointState or ChannelState record into the video module
Output: true when the state was loaded
*/
EXPORT bool CALL GpuCaptureLoadState(uint16_t type, const uint8_t * data, uint32_t size)
{
    return g_videoManager && g_videoManager->CaptureLoadState(type, data, size);
}

IVideo * CALL CreateVideo(IRenderWindow & renderWindow, ISystemModules & modules)
{
    if (g_notify == nullptr)
    {
        return nullptr;
    }
    if (g_videoManager.get() != nullptr)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return nullptr;
    }
    g_videoManager = std::make_unique<VideoManager>(renderWindow, modules);
    return g_videoManager.get();
}

void CALL DestroyVideo(IVideo * video)
{
    if (video == nullptr || g_videoManager.get() != video)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return;
    }
    g_videoManager->Shutdown();
    CleanupVideoSetting();
    g_videoManager = nullptr;
}

#ifdef _WIN32
extern "C" int __stdcall DllMain(void * /*hinst*/, unsigned long /*fdwReason*/, void * /*lpReserved*/)
{
    return true;
}
#endif
