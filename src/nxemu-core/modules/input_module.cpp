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
    bool res = true;
    if (!m_lib.GetSymbol("CreateInput", &m_CreateInput))
    {
        m_CreateInput = dummyCreateInput;
        res = false;
    }
    if (!m_lib.GetSymbol("DestroyInput", &m_DestroyInput))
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
