#include "audio_settings.h"
#include "audio_system.h"
#include <memory>
#include <module_common/module_setup.h>
#include <stdio.h>

std::unique_ptr<AudioSystem> g_audioSystem;
IModuleNotification * g_notify = nullptr;
IModuleSettings * g_settings = nullptr;

void CALL GetModuleInfo(MODULE_INFO * info)
{
    info->version = MODULE_AUDIO_SPECS_VERSION;
    info->type = MODULE_TYPE_AUDIO;
#ifdef _DEBUG
    sprintf(info->name, "NxEmu Audio Plugin (Debug)");
#else
    sprintf(info->name, "NxEmu Audio Plugin");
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
    if (g_audioSystem)
    {
        g_audioSystem.reset();
        CleanupAudioSettings();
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
    SaveAudioSettings();
}

IAudio * CALL CreateAudio(ISystemModules & /*modules*/)
{
    if (g_notify == nullptr)
    {
        return nullptr;
    }
    if (g_audioSystem.get() != nullptr)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return nullptr;
    }
    SetupAudioSettings();
    g_audioSystem = std::make_unique<AudioSystem>();
    return g_audioSystem.get();
}

void CALL DestroyAudio(IAudio * audio)
{
    if (audio == nullptr || g_audioSystem.get() != audio)
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
        return;
    }
    g_audioSystem.reset();
    CleanupAudioSettings();
}

#ifdef _WIN32
extern "C" int __stdcall DllMain(void * /*hinst*/, unsigned long /*fdwReason*/, void * /*lpReserved*/)
{
    return true;
}
#endif
