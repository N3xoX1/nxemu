#include "module_base.h"
#include <yuzu_common/logging/backend.h>
#ifdef ANDROID
#include <yuzu_common/android/java_bridge.h>
#endif

ModuleBase::ModuleBase() :
    m_moduleInfo({0}),
    SystemReady(nullptr),
    EmulationStarting(nullptr),
    EmulationStopping(nullptr),
    ModuleCleanup(nullptr),
    FlushSettings(nullptr)
{
}

ModuleBase::~ModuleBase()
{
    ModuleDone(false);
}

bool ModuleBase::Load(const char * fileName, IModuleNotification * notification, IModuleSettings * settings)
{
    ModuleDone();
    if (!m_lib.Open(fileName))
    {
        return false;
    }

    ModuleBase::tyGetModuleInfo GetModuleInfo = nullptr;
    if (!m_lib.GetSymbol("GetModuleInfo", &GetModuleInfo))
    {
        return false;
    }

    GetModuleInfo(&m_moduleInfo);
    if (!ValidVersion(m_moduleInfo))
    {
        return false;
    }
    if (m_moduleInfo.type != ModuleType())
    {
        return false;
    }

    ModuleBase::tyModuleInitialize ModuleInitialize = nullptr;
    if (!m_lib.GetSymbol("ModuleInitialize", &ModuleInitialize) ||
        !m_lib.GetSymbol("ModuleCleanup", &ModuleCleanup) ||
        !m_lib.GetSymbol("SystemReady", &SystemReady) ||
        !m_lib.GetSymbol("EmulationStarting", &EmulationStarting) ||
        !m_lib.GetSymbol("EmulationStopping", &EmulationStopping) ||
        !m_lib.GetSymbol("FlushSettings", &FlushSettings))
    {
        return false;
    }

    if (!LoadFunctions())
    {
        return false;
    }

    ModuleInterfaces interfaces = {0};
    interfaces.notification = notification;
    interfaces.settings = settings;
    interfaces.logger = Common::Log::ModuleLogger();
#ifdef ANDROID
    interfaces.java_vm = GetJavaVM();
    interfaces.native_library_class = GetNativeLibraryGlobalRef();
#else
    interfaces.java_vm = nullptr;
    interfaces.native_library_class = nullptr;
#endif
    if (ModuleInitialize(interfaces) != 0)
    {
        return false;
    }
    return true;
}

bool ModuleBase::ValidVersion(MODULE_INFO & info)
{
    if (info.type == MODULE_TYPE_LOADER && info.version == MODULE_LOADER_SPECS_VERSION)
    {
        return true;
    }
    if (info.type == MODULE_TYPE_CPU && info.version == MODULE_CPU_SPECS_VERSION)
    {
        return true;
    }
    if (info.type == MODULE_TYPE_VIDEO && info.version == MODULE_VIDEO_SPECS_VERSION)
    {
        return true;
    }
    if (info.type == MODULE_TYPE_OPERATING_SYSTEM && info.version == MODULE_OPERATING_SYSTEM_SPECS_VERSION)
    {
        return true;
    }
    if (info.type == MODULE_TYPE_INPUT && info.version == MODULE_INPUT_SPECS_VERSION)
    {
        return true;
    }
    if (info.type == MODULE_TYPE_AUDIO && info.version == MODULE_AUDIO_SPECS_VERSION)
    {
        return true;
    }
    return false;
}

void ModuleBase::ModuleDone(bool callUnloadModule)
{
    if (!m_lib.IsOpen())
    {
        return;
    }
    if (ModuleCleanup != nullptr)
    {
        ModuleCleanup();    
    }
    if (callUnloadModule)
    {
        UnloadModule();
    }
    m_lib.Close();
    ModuleCleanup = nullptr;
    SystemReady = nullptr;
    EmulationStarting = nullptr;
    EmulationStopping = nullptr;
    FlushSettings = nullptr;
}