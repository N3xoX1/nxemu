// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <shared_mutex>

#include "yuzu_common/spin_lock.h"

namespace Common {

/// A mutex for short holds taken from several threads: a waiter spins a little before it sleeps,
/// as waking a sleeping thread costs far more than the holds
class SpinThenBlockMutex {
public:
    void lock() {
        for (unsigned spin = 0; spin < MaxSpins; ++spin) {
            // Reads first: a try on a held lock writes its cache line, which slows the holder
            if (!held.load(std::memory_order_relaxed) && plain_lock.try_lock()) {
                held.store(true, std::memory_order_relaxed);
                return;
            }
            ThreadPause();
        }
        plain_lock.lock();
        held.store(true, std::memory_order_relaxed);
    }

    bool try_lock() {
        if (!plain_lock.try_lock()) {
            return false;
        }
        held.store(true, std::memory_order_relaxed);
        return true;
    }

    void unlock() {
        held.store(false, std::memory_order_relaxed);
        plain_lock.unlock();
    }

private:
    static constexpr unsigned MaxSpins = 2048;

#ifdef _MSC_VER
    // MSVC's std::shared_mutex is a bare SRW lock, with less bookkeeping than its std::mutex
    using PlainLock = std::shared_mutex;
#else
    using PlainLock = std::mutex;
#endif

    std::atomic<bool> held{false};
    PlainLock plain_lock;
};

} // namespace Common
