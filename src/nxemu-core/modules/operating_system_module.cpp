#include "operating_system_module.h"

OperatingSystemModule::OperatingSystemModule() :
    m_CreateOS(dummyCreateOS),
    m_DestroyOS(dummyDestroyOS)
{
}

void OperatingSystemModule::UnloadModule()
{
}

bool OperatingSystemModule::LoadFunctions()
{
    // Optional export: older OS modules keep their previous shutdown behavior.
    m_lib.GetSymbol("PrepareEmulationStopping", &m_PrepareEmulationStopping);

    bool res = true;
    if (!m_lib.GetSymbol("CreateOperatingSystem", &m_CreateOS))
    {
        m_CreateOS = dummyCreateOS;
        res = false;
    }
    if (!m_lib.GetSymbol("DestroyOperatingSystem", &m_DestroyOS))
    {
        m_DestroyOS = dummyDestroyOS;
        res = false;
    }
    return res;
}

MODULE_TYPE OperatingSystemModule::ModuleType() const
{
    return MODULE_TYPE_OPERATING_SYSTEM;
}

IOperatingSystem * OperatingSystemModule::dummyCreateOS(ISystemModules & /*modules*/)
{
    return nullptr;
}

void OperatingSystemModule::dummyDestroyOS(IOperatingSystem * /*Video*/)
{
}
