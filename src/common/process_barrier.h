// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Common
{

/// A full memory barrier on every running thread of the process, paid by the caller alone.
/// Once it returns, what the other threads stored before is visible, and what they load next
/// is not older than what the caller stored before. Takes microseconds.
/// Returns false where the system has none: nothing was done.
bool ProcessMemoryBarrier();

} // namespace Common
