#include "dynamic_library.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

std::string DynamicLibrary::GetFilename(const char * name)
{
#if defined(_WIN32)
    return std::string(name) + ".dll";
#elif defined(__APPLE__)
    return "lib" + std::string(name) + ".dylib";
#else
    return "lib" + std::string(name) + ".so";
#endif
}

std::string DynamicLibrary::GetFilename(const char * name, uint32_t majorVersion)
{
    std::string version = std::to_string(majorVersion);
#if defined(_WIN32)
    return std::string(name) + "-" + version + ".dll";
#elif defined(__APPLE__)
    return "lib" + std::string(name) + "." + version + ".dylib";
#else
    return "lib" + std::string(name) + ".so." + version;
#endif
}

DynamicLibrary::~DynamicLibrary()
{
    Close();
}

bool DynamicLibrary::Open(const char * utf8Path)
{
    Close();
    if (utf8Path == nullptr)
    {
        return false;
    }
#ifdef _WIN32
    int32_t length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8Path, -1, nullptr, 0);
    if (length == 0)
    {
        return false;
    }
    std::wstring widePath(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8Path, -1, widePath.data(), length);

    DWORD previousMode = GetThreadErrorMode();
    SetThreadErrorMode(previousMode | SEM_FAILCRITICALERRORS, nullptr);
    m_handle = LoadLibraryW(widePath.c_str());
    SetThreadErrorMode(previousMode, nullptr);
#else
    m_handle = dlopen(utf8Path, RTLD_NOW | RTLD_LOCAL);
#endif
    return m_handle != nullptr;
}

bool DynamicLibrary::OpenProgram()
{
    Close();
#ifdef _WIN32
    HMODULE module = nullptr;
    GetModuleHandleExW(0, nullptr, &module);
    m_handle = module;
#else
    m_handle = dlopen(nullptr, RTLD_NOW);
#endif
    return m_handle != nullptr;
}

void DynamicLibrary::Adopt(void * handle)
{
    Close();
    m_handle = handle;
}

void DynamicLibrary::Close()
{
    if (m_handle == nullptr)
    {
        return;
    }
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(m_handle));
#else
    dlclose(m_handle);
#endif
    m_handle = nullptr;
}

void * DynamicLibrary::GetSymbolAddress(const char * name) const
{
    if (m_handle == nullptr || name == nullptr)
    {
        return nullptr;
    }
#ifdef _WIN32
    return reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(m_handle), name));
#else
    return dlsym(m_handle, name);
#endif
}
