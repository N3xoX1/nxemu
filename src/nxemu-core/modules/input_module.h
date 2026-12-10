#pragma once
#include "module_base.h"
#include <nxemu-module-spec/input.h>

class InputModule :
    public ModuleBase
{
public:
    typedef IInput *(CALL * tyCreateInput)(ISystemModules & modules);
    typedef void(CALL * tyDestroyInput)(IInput * input);

    InputModule();
    ~InputModule() = default;

    IInput * CreateInput(ISystemModules & modules) const
    {
        return m_CreateInput(modules);
    }
    void DestroyInput(IInput * input) const
    {
        m_DestroyInput(input);
    }

protected:
    void UnloadModule(void);
    bool LoadFunctions(void);
    MODULE_TYPE ModuleType() const;

private:
    InputModule(const InputModule &) = delete;
    InputModule & operator=(const InputModule &) = delete;

    static IInput * CALL dummyCreateInput(ISystemModules & modules);
    static void CALL dummyDestroyInput(IInput * input);

    tyCreateInput m_CreateInput;
    tyDestroyInput m_DestroyInput;
};
