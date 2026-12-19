#include "cpu_module.h"
#include "notification.h"

CpuModule::CpuModule() :
    m_createCpu(dummyCreateCpu),
    m_destroyCpu(dummyDestroyCpu)
{
}

void CpuModule::UnloadModule(void)
{
    m_createCpu = dummyCreateCpu;
    m_destroyCpu = dummyDestroyCpu;
}

bool CpuModule::LoadFunctions(void)
{
    bool res = true;
    if (!m_lib.GetSymbol("CreateCpu", &m_createCpu))
    {
        m_createCpu = dummyCreateCpu;
        res = false;
    }
    if (!m_lib.GetSymbol("DestroyCpu", &m_destroyCpu))
    {
        m_destroyCpu = dummyDestroyCpu;
        res = false;
    }
    return res;
}

MODULE_TYPE CpuModule::ModuleType() const
{
    return MODULE_TYPE_CPU;
}

ICpu * CpuModule::dummyCreateCpu(ISystemModules & /*system*/)
{
    return nullptr;
}

void CpuModule::dummyDestroyCpu(ICpu * /*cpu*/)
{
}
