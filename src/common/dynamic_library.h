#pragma once
#include <stdint.h>
#include <string>
#include <type_traits>

class DynamicLibrary
{
public:
    DynamicLibrary() = default;
    ~DynamicLibrary();

    DynamicLibrary(const DynamicLibrary &) = delete;
    DynamicLibrary & operator=(const DynamicLibrary &) = delete;

    static std::string GetFilename(const char * name);
    static std::string GetFilename(const char * name, uint32_t majorVersion);

    bool Open(const char * utf8Path);
    bool OpenProgram();
    void Adopt(void * handle);
    void Close();

    bool IsOpen() const
    {
        return m_handle != nullptr;
    }

    template <typename T>
    bool GetSymbol(const char * name, T * symbol) const
    {
        static_assert(std::is_pointer_v<T>);
        *symbol = reinterpret_cast<T>(GetSymbolAddress(name));
        return *symbol != nullptr;
    }

private:
    void * GetSymbolAddress(const char * name) const;

    void * m_handle = nullptr;
};
