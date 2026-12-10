// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "applets/error.h"
#include "core/hle/result.h"
#include "yuzu_common/logging/log.h"

ErrorApplet::~ErrorApplet() = default;

void DefaultErrorApplet::Close()
{
}

void DefaultErrorApplet::ShowError(uint32_t error_category, uint32_t error_number, void * user_data, SimpleFinishedFn finished) const
{
    LOG_CRITICAL(Service_Fatal, "Application requested error display: {:04}-{:04}", error_category, error_number);
    if (finished != nullptr)
    {
        finished(user_data);
    }
}

void DefaultErrorApplet::ShowErrorWithTimestamp(uint32_t error_category, uint32_t error_number, int64_t time_unix_seconds, void * user_data, SimpleFinishedFn finished) const
{
    LOG_CRITICAL(Service_Fatal, "Application requested error display: {:04}-{:04} with timestamp={}", error_category, error_number, time_unix_seconds);
    if (finished != nullptr)
    {
        finished(user_data);
    }
}

void DefaultErrorApplet::ShowCustomErrorText(uint32_t error_category, uint32_t error_number, const char * dialog_text_utf8, const char * fullscreen_text_utf8, void * user_data, SimpleFinishedFn finished) const
{
    LOG_CRITICAL(Service_Fatal, "Application requested custom error with error_code={:04}-{:04}", error_category, error_number);
    LOG_CRITICAL(Service_Fatal, "    Dialog Text: {}", dialog_text_utf8 != nullptr ? dialog_text_utf8 : "");
    LOG_CRITICAL(Service_Fatal, "    Fullscreen Text: {}", fullscreen_text_utf8 != nullptr ? fullscreen_text_utf8 : "");
    if (finished != nullptr)
    {
        finished(user_data);
    }
}
