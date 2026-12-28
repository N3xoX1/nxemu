// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nxemu-module-spec/base.h>
#include "nxemu-core/logging/filter.h"

namespace Common::Log {

class Filter;

/// Initializes the logging system. This should be the first thing called in main.
void Initialize(const char * filterType, const char * logFile = nullptr);

void Start();

/// Explicitly stops the logger thread and flushes the buffers
void Stop();

/// Writes the queued messages and flushes the buffers; the logger thread keeps running
void Flush();

void DisableLoggingInTests();

/**
 * The global filter will prevent any messages from even being processed if they are filtered.
 */
void SetGlobalFilter(const Filter& filter);

void ResetFilter(const char * filterType);

void SetColorConsoleBackendEnabled(bool enabled);

/// Flushes the log file after each message, so that a crash loses as little as possible. Turning it
/// off first writes the messages that are still queued.
void SetFlushEachEntry(bool flush);

// Queues a message a module formatted, if the filter lets it through.
void LogMessage(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_num, const char * function, const char * message);
} // namespace Common::Log
