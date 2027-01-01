#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

#include "common/std_string.h"

namespace
{

int failures = 0;

void Check(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        ++failures;
    }
}

void CheckUTF8ToUTF16(const char * utf8, const std::u16string & expected, bool expectedValid, const char * what)
{
    bool valid = !expectedValid;
    Check(stdstr(utf8).ToU16String(&valid) == expected, what);
    Check(valid == expectedValid, what);
}

void CheckUTF16ToUTF8(const std::u16string & utf16, const std::string & expected, bool expectedValid, const char * what)
{
    bool valid = !expectedValid;
    Check(stdstr().FromUTF16(utf16, &valid) == expected, what);
    Check(valid == expectedValid, what);
}

} // namespace

int main()
{
    for (const char * text : {"", "ASCII", "\xc3\x89" "dition", "\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80", "\xf0\x9f\x8c\x8d"})
    {
        Check(stdstr(text).IsValidUTF8(), "valid UTF-8");
    }
    for (const char * text : {"\x80", "\xc0\xaf", "\xe0\x80\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xe2\x82"})
    {
        Check(!stdstr(text).IsValidUTF8(), "malformed UTF-8 rejected");
    }

    CheckUTF8ToUTF16("ASCII", u"ASCII", true, "ASCII to UTF-16");
    CheckUTF8ToUTF16("\xc3\x89" "dition", u"\u00c9dition", true, "two byte sequence to UTF-16");
    CheckUTF8ToUTF16("\xe3\x82\xbc", u"\u30bc", true, "three byte sequence to UTF-16");
    CheckUTF8ToUTF16("\xf0\x9f\x8c\x8d", u"\xd83c\xdf0d", true, "four byte sequence to a surrogate pair");
    CheckUTF8ToUTF16("a\x80" "b", u"a\ufffdb", false, "stray continuation byte replaced");
    CheckUTF8ToUTF16("\xc0\xaf", u"\ufffd\ufffd", false, "overlong form replaced");
    CheckUTF8ToUTF16("\xed\xa0\x80", u"\ufffd\ufffd\ufffd", false, "encoded surrogate replaced");
    CheckUTF8ToUTF16("\xe2\x82" "A", u"\ufffdA", false, "truncated sequence keeps the next character");
    CheckUTF8ToUTF16("\xe2\x82", u"\ufffd", false, "sequence cut at the end replaced");

    CheckUTF16ToUTF8(u"ASCII", "ASCII", true, "ASCII to UTF-8");
    CheckUTF16ToUTF8(u"\u00c9", "\xc3\x89", true, "two byte sequence to UTF-8");
    CheckUTF16ToUTF8(u"\u30bc", "\xe3\x82\xbc", true, "three byte sequence to UTF-8");
    CheckUTF16ToUTF8(u"\xd83c\xdf0d", "\xf0\x9f\x8c\x8d", true, "surrogate pair to UTF-8");
    CheckUTF16ToUTF8(std::u16string(1, char16_t(0xd800)), "\xef\xbf\xbd", false, "high surrogate at the end replaced");
    CheckUTF16ToUTF8(std::u16string{char16_t(0xd800), u'A'}, "\xef\xbf\xbd" "A", false, "unpaired high surrogate replaced");
    CheckUTF16ToUTF8(std::u16string(1, char16_t(0xdc00)), "\xef\xbf\xbd", false, "lone low surrogate replaced");

    const std::array<char, 4> unterminated = {'a', 'b', 'c', 'd'};
    const std::array<char, 4> terminated = {'a', 'b', '\0', 'd'};
    const std::array<uint8_t, 3> bytes = {'x', 'y', '\0'};
    const std::array<char16_t, 4> utf16 = {u'a', u'b', u'\0', u'd'};
    Check(stdstr().FromNulTerminated(unterminated) == "abcd", "buffer without a NUL is read to its end");
    Check(stdstr().FromNulTerminated(terminated) == "ab", "buffer stops at the first NUL");
    Check(stdstr().FromNulTerminated(bytes) == "xy", "byte buffer stops at the first NUL");
    Check(stdstr::U16FromNulTerminated(utf16) == u"ab", "UTF-16 buffer stops at the first NUL");

    Check(stdstr("\xc3\x89" "A").ToLower() == "\xc3\x89" "a", "lower case leaves UTF-8 bytes alone");
    Check(stdstr("\xc3\xa9" "a").ToUpper() == "\xc3\xa9" "A", "upper case leaves UTF-8 bytes alone");

#ifdef _WIN32
    bool valid = false;
    Check(stdstr("\xf0\x9f\x8c\x8d").ToUTF16(&valid) == L"\xd83c\xdf0d" && valid, "UTF-8 to wide string");
    Check(stdstr().FromUTF16(L"\xd83c\xdf0d", &valid) == "\xf0\x9f\x8c\x8d" && valid, "wide string to UTF-8");
    Check(stdstr("x").FromUTF16(static_cast<const wchar_t *>(nullptr)).empty(), "null wide string is empty");
#endif

    if (failures != 0)
    {
        return 1;
    }
    std::printf("std_string: all checks passed\n");
    return 0;
}
