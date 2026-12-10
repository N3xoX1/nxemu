#include "input_module.h"

InputModule::InputModule() :
    m_CreateInput(dummyCreateInput),
    m_DestroyInput(dummyDestroyInput)
{
}

void InputModule::UnloadModule()
{
}

bool InputModule::LoadFunctions()
{
    m_CreateInput = (tyCreateInput)DynamicLibraryGetProc(m_lib, "CreateInput");
    m_DestroyInput = (tyDestroyInput)DynamicLibraryGetProc(m_lib, "DestroyInput");

    bool res = true;
    if (m_CreateInput == nullptr)
    {
        m_CreateInput = dummyCreateInput;
        res = false;
    }
    if (m_DestroyInput == nullptr)
    {
        m_DestroyInput = dummyDestroyInput;
        res = false;
    }
    return res;
}

MODULE_TYPE InputModule::ModuleType() const
{
    return MODULE_TYPE_INPUT;
}

IInput * InputModule::dummyCreateInput(ISystemModules & /*modules*/)
{
    return nullptr;
}

void InputModule::dummyDestroyInput(IInput * /*input*/)
{
}
