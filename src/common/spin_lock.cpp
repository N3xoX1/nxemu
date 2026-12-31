// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/spin_lock.h"

#if _MSC_VER
#include <intrin.h>
#if _M_AMD64
#define __x86_64__ 1
#endif
#if _M_ARM64
#define __aarch64__ 1
#endif
#else
#if __x86_64__
#include <xmmintrin.h>
#endif
#endif

namespace Common
{

void ThreadPause()
{
#if __x86_64__
    _mm_pause();
#elif __aarch64__ && _MSC_VER
    __yield();
#elif __aarch64__
    asm("yield");
#endif
}

void SpinLock::lock()
{
    while (lck.test_and_set(std::memory_order_acquire))
    {
        // Poll shared cache lines without acquiring exclusive ownership on every retry.
        do
        {
            ThreadPause();
        } while (lck.test(std::memory_order_relaxed));
    }
}

bool SpinLock::lock_or_cancel(const std::atomic<bool> & cancel)
{
    while (lck.test_and_set(std::memory_order_acquire))
    {
        do
        {
            if (cancel.load(std::memory_order_seq_cst))
            {
                return false;
            }
            ThreadPause();
        } while (lck.test(std::memory_order_relaxed));
    }
    return true;
}

void SpinLock::unlock()
{
    lck.clear(std::memory_order_release);
}

bool SpinLock::try_lock()
{
    if (lck.test_and_set(std::memory_order_acquire))
    {
        return false;
    }
    return true;
}

} // namespace Common
