#pragma once

class stdstr;

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

typedef std::vector<stdstr> strvector;

class stdstr :
    public std::string
{
public:
    stdstr();
    stdstr(const std::string & str);
    stdstr(const stdstr & str);
    stdstr(const char * str);

    strvector Tokenize(char delimiter) const;
    strvector Tokenize(const char * delimiter) const;
    void Format(const char * strFormat, ...);
    stdstr & ToLower();
    stdstr & ToUpper();

    stdstr & Replace(const char search, const char replace);
    stdstr & Replace(const char * search, const char replace);
    stdstr & Replace(const std::string & search, const std::string & replace);

    stdstr & Trim(const char * chars2remove = "\t ");
    stdstr & TrimLeft(const char * chars2remove = "\t ");
    stdstr & TrimRight(const char * chars2remove = "\t ");

    stdstr & FromNulTerminated(std::span<const char> buffer);
    stdstr & FromNulTerminated(std::span<const uint8_t> buffer);
    static std::u16string U16FromNulTerminated(std::span<const char16_t> buffer);

    // Each malformed sequence becomes U+FFFD and sets success to false
    bool IsValidUTF8() const;
    stdstr & FromUTF16(std::u16string_view utf16Source, bool * success = nullptr);
    std::u16string ToU16String(bool * success = nullptr) const;
#ifdef _WIN32
    stdstr & FromUTF16(const wchar_t * utf16Source, bool * success = nullptr);
    std::wstring ToUTF16(bool * success = nullptr) const;
#endif

    void ArgFormat(const char * format, va_list & args);
};

class stdstr_f : public stdstr
{
public:
    stdstr_f(const char * strFormat, ...);
};
