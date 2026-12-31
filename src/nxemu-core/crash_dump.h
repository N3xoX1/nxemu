// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

#ifdef _WIN32
struct _EXCEPTION_POINTERS;
#endif

namespace Common {

/// Makes a crash of this process leave a file in a directory, where only the last ones are kept:
/// a minidump on Windows, written by WriteCrashDump, and a text report on Linux and macOS, written
/// by signal handlers. Everything that a crash could prevent is done here. Does nothing elsewhere.
/// Call it before anything that installs signal handlers, as those pass on what is not theirs.
void PrepareCrashDumps(const std::filesystem::path& directory, const char* version);

/// The newest crash file of a directory, empty when it has none or when it was returned before.
std::filesystem::path TakeNewCrashDump(const std::filesystem::path& directory);

#ifdef _WIN32
/// Writes a minidump for an exception of the calling thread. Returns its path, or null when dumps
/// are not prepared or it could not be written. Only the first call writes one: the others wait for
/// it and return the same.
const wchar_t* WriteCrashDump(_EXCEPTION_POINTERS* exception);

/// Why Windows last refused to write one, 0 when it did not.
unsigned long CrashDumpError();
#endif

} // namespace Common
