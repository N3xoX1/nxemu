#include "std_string.h"
#include "platform.h"
#include <algorithm>
#include <cstring>
#ifdef _WIN32
#include <Windows.h>
#endif

stdstr::stdstr()
{
}

stdstr::stdstr(const std::string & str) :
    std::string(str)
{
}

stdstr::stdstr(const stdstr & str) :
    std::string((const std::string &)str)
{
}

stdstr::stdstr(const char * str) :
    std::string(str ? str : "")
{
}

strvector stdstr::Tokenize(const char * delimiter) const
{
    strvector tokens;

    stdstr::size_type lastPos = find_first_not_of(delimiter, 0);
    stdstr::size_type pos = find_first_of(delimiter, lastPos);
    size_t delLen = strlen(delimiter);
    while (stdstr::npos != pos)
    {
        tokens.push_back(substr(lastPos, pos - lastPos));
        lastPos = pos + delLen;
        pos = find_first_of(delimiter, lastPos);
    }
    if (stdstr::npos != lastPos)
    {
        tokens.push_back(substr(lastPos));
    }
    return tokens;
}

strvector stdstr::Tokenize(char delimiter) const
{
    strvector tokens;

    stdstr::size_type lastPos = find_first_not_of(delimiter, 0);
    stdstr::size_type pos = find_first_of(delimiter, lastPos);
    while (stdstr::npos != pos)
    {
        tokens.push_back(substr(lastPos, pos - lastPos));
        lastPos = pos + 1;
        pos = find_first_of(delimiter, lastPos);
    }
    if (stdstr::npos != lastPos)
    {
        tokens.push_back(substr(lastPos));
    }
    return tokens;
}

void stdstr::Format(const char * strFormat, ...)
{
    va_list args;
    va_start(args, strFormat);
    ArgFormat(strFormat, args);
    va_end(args);
}

stdstr & stdstr::ToLower()
{
    std::transform(begin(), end(), begin(), [](unsigned char c) { return (char)tolower(c); });
    return *this;
}

stdstr & stdstr::ToUpper()
{
    std::transform(begin(), end(), begin(), [](unsigned char c) { return (char)toupper(c); });
    return *this;
}

stdstr & stdstr::Replace(const char search, const char replace)
{
    std::string & str = *this;
    std::string::size_type pos = str.find(search);
    while (pos != std::string::npos)
    {
        str.replace(pos, 1, &replace);
        pos = str.find(search, pos + 1);
    }
    return *this;
}

stdstr & stdstr::Replace(const char * search, const char replace)
{
    std::string & str = *this;
    std::string::size_type pos = str.find(search);
    size_t SearchSize = strlen(search);
    while (pos != std::string::npos)
    {
        str.replace(pos, SearchSize, &replace);
        pos = str.find(search, pos + 1);
    }
    return *this;
}

stdstr & stdstr::Replace(const std::string & search, const std::string & replace)
{
    std::string & str = *this;
    std::string::size_type pos = str.find(search);
    size_t SearchSize = search.size();
    while (pos != std::string::npos)
    {
        str.replace(pos, SearchSize, replace);
        pos = str.find(search, pos + replace.length());
    }
    return *this;
}

stdstr & stdstr::TrimLeft(const char * chars2remove)
{
    if (!empty())
    {
        std::string::size_type pos = find_first_not_of(chars2remove);
        if (pos != std::string::npos)
        {
            erase(0, pos);
        }
        else
        {
            erase(begin(), end());
        }
    }
    return *this;
}

stdstr & stdstr::TrimRight(const char * chars2remove)
{
    if (!empty())
    {
        std::string::size_type pos = find_last_not_of(chars2remove);
        if (pos != std::string::npos)
        {
            erase(pos + 1);
        }
        else
        {
            erase(begin(), end());
        }
    }
    return *this;
}

stdstr & stdstr::Trim(const char * chars2remove)
{
    if (!empty())
    {
        std::string::size_type pos = find_first_not_of(chars2remove);
        if (pos != std::string::npos)
        {
            erase(0, pos);
        }
        else
        {
            erase(begin(), end());
        }

        pos = find_last_not_of(chars2remove);
        if (pos != std::string::npos)
        {
            erase(pos + 1);
        }
        else
        {
            erase(begin(), end());
        }
    }
    return *this;
}

namespace
{

const char32_t ReplacementCharacter = 0xFFFD;

// The bounds of each continuation byte reject overlong forms, surrogates and values past U+10FFFF
char32_t DecodeUTF8(const unsigned char *& it, const unsigned char * end, bool & valid)
{
    const unsigned char lead = *it++;
    if (lead < 0x80)
    {
        return lead;
    }
    uint32_t remaining = 0;
    char32_t value = 0;
    unsigned char lower = 0x80, upper = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF)
    {
        remaining = 1;
        value = lead & 0x1F;
    }
    else if (lead >= 0xE0 && lead <= 0xEF)
    {
        remaining = 2;
        value = lead & 0x0F;
        lower = lead == 0xE0 ? 0xA0 : 0x80;
        upper = lead == 0xED ? 0x9F : 0xBF;
    }
    else if (lead >= 0xF0 && lead <= 0xF4)
    {
        remaining = 3;
        value = lead & 0x07;
        lower = lead == 0xF0 ? 0x90 : 0x80;
        upper = lead == 0xF4 ? 0x8F : 0xBF;
    }
    else
    {
        valid = false;
        return ReplacementCharacter;
    }
    for (; remaining > 0; remaining--)
    {
        if (it == end || *it < lower || *it > upper)
        {
            valid = false;
            return ReplacementCharacter;
        }
        value = (value << 6) | (*it++ & 0x3F);
        lower = 0x80;
        upper = 0xBF;
    }
    return value;
}

template <typename Char>
char32_t DecodeUTF16(const Char *& it, const Char * end, bool & valid)
{
    const char32_t unit = static_cast<char16_t>(*it++);
    if (unit < 0xD800 || unit > 0xDFFF)
    {
        return unit;
    }
    if (unit <= 0xDBFF && it != end && *it >= 0xDC00 && *it <= 0xDFFF)
    {
        return 0x10000 + ((unit - 0xD800) << 10) + (static_cast<char16_t>(*it++) - 0xDC00);
    }
    valid = false;
    return ReplacementCharacter;
}

void AppendUTF8(std::string & output, char32_t value)
{
    if (value < 0x80)
    {
        output += static_cast<char>(value);
    }
    else if (value < 0x800)
    {
        output += static_cast<char>(0xC0 | (value >> 6));
        output += static_cast<char>(0x80 | (value & 0x3F));
    }
    else if (value < 0x10000)
    {
        output += static_cast<char>(0xE0 | (value >> 12));
        output += static_cast<char>(0x80 | ((value >> 6) & 0x3F));
        output += static_cast<char>(0x80 | (value & 0x3F));
    }
    else
    {
        output += static_cast<char>(0xF0 | (value >> 18));
        output += static_cast<char>(0x80 | ((value >> 12) & 0x3F));
        output += static_cast<char>(0x80 | ((value >> 6) & 0x3F));
        output += static_cast<char>(0x80 | (value & 0x3F));
    }
}

template <typename Char>
std::string UTF16ToUTF8(const Char * it, const Char * end, bool * success)
{
    std::string output;
    output.reserve(end - it);
    bool valid = true;
    while (it != end)
    {
        AppendUTF8(output, DecodeUTF16(it, end, valid));
    }
    if (success != nullptr)
    {
        *success = valid;
    }
    return output;
}

template <typename Char>
std::basic_string<Char> UTF8ToUTF16(const std::string & input, bool * success)
{
    std::basic_string<Char> output;
    output.reserve(input.size());
    const unsigned char * it = reinterpret_cast<const unsigned char *>(input.data());
    const unsigned char * end = it + input.size();
    bool valid = true;
    while (it != end)
    {
        const char32_t value = DecodeUTF8(it, end, valid);
        if (value < 0x10000)
        {
            output += static_cast<Char>(value);
        }
        else
        {
            output += static_cast<Char>(0xD800 + ((value - 0x10000) >> 10));
            output += static_cast<Char>(0xDC00 + ((value - 0x10000) & 0x3FF));
        }
    }
    if (success != nullptr)
    {
        *success = valid;
    }
    return output;
}

} // namespace

stdstr & stdstr::FromNulTerminated(std::span<const char> buffer)
{
    assign(buffer.begin(), std::find(buffer.begin(), buffer.end(), '\0'));
    return *this;
}

stdstr & stdstr::FromNulTerminated(std::span<const uint8_t> buffer)
{
    return FromNulTerminated(std::span<const char>(reinterpret_cast<const char *>(buffer.data()), buffer.size()));
}

std::u16string stdstr::U16FromNulTerminated(std::span<const char16_t> buffer)
{
    return std::u16string(buffer.begin(), std::find(buffer.begin(), buffer.end(), u'\0'));
}

bool stdstr::IsValidUTF8() const
{
    const unsigned char * it = reinterpret_cast<const unsigned char *>(data());
    const unsigned char * end = it + size();
    bool valid = true;
    while (valid && it != end)
    {
        DecodeUTF8(it, end, valid);
    }
    return valid;
}

stdstr & stdstr::FromUTF16(std::u16string_view utf16Source, bool * success)
{
    *this = UTF16ToUTF8(utf16Source.data(), utf16Source.data() + utf16Source.size(), success);
    return *this;
}

std::u16string stdstr::ToU16String(bool * success) const
{
    return UTF8ToUTF16<char16_t>(*this, success);
}

#ifdef _WIN32
stdstr & stdstr::FromUTF16(const wchar_t * utf16Source, bool * success)
{
    const std::wstring_view source = utf16Source != nullptr ? std::wstring_view(utf16Source) : std::wstring_view();
    *this = UTF16ToUTF8(source.data(), source.data() + source.size(), success);
    return *this;
}

std::wstring stdstr::ToUTF16(bool * success) const
{
    return UTF8ToUTF16<wchar_t>(*this, success);
}
#endif

void stdstr::ArgFormat(const char * strFormat, va_list & args)
{
#pragma warning(push)
#pragma warning(disable : 4996)

    size_t nlen = _vscprintf(strFormat, args) + 1;
    char * buffer = (char *)alloca(nlen * sizeof(char));
    buffer[nlen - 1] = 0;
    if (buffer != nullptr)
    {
        vsprintf(buffer, strFormat, args);
        *this = buffer;
    }
#pragma warning(pop)
}

stdstr_f::stdstr_f(const char * strFormat, ...)
{
    va_list args;
    va_start(args, strFormat);
    ArgFormat(strFormat, args);
    va_end(args);
}
