// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The emulator's log and assert backend, reduced for the standalone tools: the A64 disassembler
// used by the Dynarmic block log needs them. Critical messages go to stderr.
#include <yuzu_common/logging/log.h>
#include <common/asserts.h>

#include <cstdio>
#include <cstdlib>
#include <string>

namespace Common::Log {

namespace {
struct CriticalOnly {
    CriticalOnly() {
        std::fill(std::begin(g_classLevel), std::end(g_classLevel), LogLevel::Critical);
    }
};
}  // namespace

LogLevel g_classLevel[(uint8_t)LogClass::Count];
static CriticalOnly s_critical_only;

void FmtLogMessageImpl(LogClass, LogLevel, const char* filename, unsigned int line_num, const char*,
                       const char* format, const fmt::format_args& args) {
    const std::string message = fmt::vformat(format, args);
    std::fprintf(stderr, "%s:%u: %s\n", filename, line_num, message.c_str());
}

}  // namespace Common::Log

void assert_fail_impl(const char* file, uint32_t line, const char*, const char* message) {
    std::fprintf(stderr, "Assertion Failed! %s:%u: %s\n", file, line, message);
}

[[noreturn]] void unreachable_impl(const char* file, uint32_t line, const char*, const char* message) {
    std::fprintf(stderr, "Unreachable code! %s:%u: %s\n", file, line, message);
    std::abort();
}
