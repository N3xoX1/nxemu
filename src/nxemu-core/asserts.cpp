// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "settings/core_settings.h"
#include <common/asserts.h>
#include <module_common/log.h>
#include <nxemu-core/logging/backend.h>
#include <stdexcept>
#include <yuzu_common/common_funcs.h>

// Modules forward their asserts here through IModuleNotification.
void assert_fail_impl(const char * file, uint32_t line, const char * function, const char * message)
{
    Common::Log::FmtLogMessage(LogClass::Debug, LogLevel::Critical, Common::Log::TrimSourcePath(file), line, function, "Assertion Failed! {}", message);
    if (coreSettings.useDebugAsserts)
    {
        Common::Log::Flush();
        Crash();
    }
}

[[noreturn]] void unreachable_impl(const char * file, uint32_t line, const char * function, const char * message)
{
    Common::Log::FmtLogMessage(LogClass::Debug, LogLevel::Critical, Common::Log::TrimSourcePath(file), line, function, "Unreachable code! {}", message);
    Common::Log::Flush();
    Crash();
    throw std::runtime_error("Unreachable code");
}
