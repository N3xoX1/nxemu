#include "loader_module.h"

LoaderModule::LoaderModule() :
    m_createSystemLoader(dummyCreateSystemLoader),
    m_destroySystemLoader(dummyDestroySystemLoader)
{
}

ISystemloader * LoaderModule::CreateSystemLoader(ISystemModules & modules) const
{
    return m_createSystemLoader(modules);
}

void LoaderModule::DestroySystemLoader(ISystemloader * loader) const
{
    m_destroySystemLoader(loader);
}

IRomInfo * LoaderModule::CachedGameInfo(const char * path) const
{
    return m_cachedGameInfo != nullptr ? m_cachedGameInfo(path) : nullptr;
}

void LoaderModule::UnloadModule(void)
{
    m_createSystemLoader = dummyCreateSystemLoader;
    m_destroySystemLoader = dummyDestroySystemLoader;
    m_cachedGameInfo = nullptr;
}

bool LoaderModule::LoadFunctions(void)
{
    m_lib.GetSymbol("CachedGameInfo", &m_cachedGameInfo);

    bool res = true;
    if (!m_lib.GetSymbol("CreateSystemLoader", &m_createSystemLoader))
    {
        m_createSystemLoader = dummyCreateSystemLoader;
        res = false;
    }
    if (!m_lib.GetSymbol("DestroySystemLoader", &m_destroySystemLoader))
    {
        m_destroySystemLoader = dummyDestroySystemLoader;
        res = false;
    }
    return res;
}

MODULE_TYPE LoaderModule::ModuleType() const
{
    return MODULE_TYPE_LOADER;
}

ISystemloader * LoaderModule::dummyCreateSystemLoader(ISystemModules & /*modules*/)
{
    return nullptr;
}

void LoaderModule::dummyDestroySystemLoader(ISystemloader * /*loader*/)
{
}
