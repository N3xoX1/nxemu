// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/process_barrier.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Common
{

bool ProcessMemoryBarrier()
{
#if defined(_WIN32)
    FlushProcessWriteBuffers();
    return true;
#elif defined(__linux__) && defined(__NR_membarrier)
    // Values of linux/membarrier.h, which old headers don't have
    constexpr int PrivateExpedited = 1 << 3;
    constexpr int RegisterPrivateExpedited = 1 << 4;
    static const bool registered = syscall(__NR_membarrier, RegisterPrivateExpedited, 0, 0) == 0;
    return registered && syscall(__NR_membarrier, PrivateExpedited, 0, 0) == 0;
#else
    return false;
#endif
}

} // namespace Common
