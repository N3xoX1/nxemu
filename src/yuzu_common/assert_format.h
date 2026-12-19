// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "common/asserts.h"
#include "yuzu_common/logging/formatter.h"

// Lets the _MSG asserts take a fmt format string and its arguments.
template <typename... Args>
void assert_fail_impl(const char * file, uint32_t line, const char * function, const char * format, const Args &... args)
{
    assert_fail_impl(file, line, function, fmt::vformat(format, fmt::make_format_args(args...)).c_str());
}

template <typename... Args>
[[noreturn]] void unreachable_impl(const char * file, uint32_t line, const char * function, const char * format, const Args &... args)
{
    unreachable_impl(file, line, function, fmt::vformat(format, fmt::make_format_args(args...)).c_str());
}
