// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <shared_mutex>

#include <cstdint>
#include "common/spin_lock.h"
#include "yuzu_video_core/lock_order.h"

namespace Common {

class RecursiveMutex {
public:
    explicit RecursiveMutex([[maybe_unused]] const char* name_ = "unnamed")
#ifdef NXEMU_CHECK_LOCK_ORDER
        : name{name_}
#endif
    {
    }
    RecursiveMutex(const RecursiveMutex&) = delete;
    RecursiveMutex& operator=(const RecursiveMutex&) = delete;

    /// Spins before it sleeps: the holder's unlock doesn't have to wake a spinning thread
    void lock() {
        const uint64_t self = ThisThreadId();
        if (IsOwnedBy(self)) {
            ++depth;
            return;
        }
        LockOrder::Wait(this, Name());
        if (!plain_lock.try_lock()) {
            waiters.fetch_add(1, std::memory_order_relaxed);
            if (!TrySpinLock()) {
                plain_lock.lock();
            }
            waiters.fetch_sub(1, std::memory_order_relaxed);
        }
        TakeOwnership(self);
    }

    [[nodiscard]] bool HasWaiters() const noexcept {
        return waiters.load(std::memory_order_relaxed) != 0;
    }

    bool try_lock() {
        const uint64_t self = ThisThreadId();
        if (IsOwnedBy(self)) {
            ++depth;
            return true;
        }
        if (!plain_lock.try_lock()) {
            return false;
        }
        TakeOwnership(self);
        return true;
    }

    void unlock() {
        if (--depth != 0) {
            return;
        }
        ReleaseOwnership();
        plain_lock.unlock();
    }

private:
    static constexpr uint64_t NoOwner = 0;
    static constexpr uint32_t MaxSpins = 4096;

#ifdef _MSC_VER
    // MSVC's std::shared_mutex is a bare SRW lock, with less bookkeeping than its std::mutex
    using PlainLock = std::shared_mutex;
#else
    using PlainLock = std::mutex;
#endif

    static uint64_t ThisThreadId() noexcept {
        static std::atomic<uint64_t> next_id{NoOwner + 1};
        thread_local const uint64_t id = next_id.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    bool IsOwnedBy(uint64_t thread_id) const noexcept {
        return owner.load(std::memory_order_relaxed) == thread_id;
    }

    void TakeOwnership(uint64_t thread_id) noexcept {
        owner.store(thread_id, std::memory_order_relaxed);
        depth = 1;
        LockOrder::Take(this, Name());
    }

    void ReleaseOwnership() noexcept {
        LockOrder::Release(this);
        owner.store(NoOwner, std::memory_order_relaxed);
    }

    const char* Name() const noexcept {
#ifdef NXEMU_CHECK_LOCK_ORDER
        return name;
#else
        return nullptr;
#endif
    }

    bool TrySpinLock() noexcept {
        for (uint32_t spin = 0; spin < MaxSpins; ++spin) {
            if (IsOwnedBy(NoOwner) && plain_lock.try_lock()) {
                return true;
            }
            ThreadPause();
        }
        return false;
    }

    std::atomic<uint64_t> owner{NoOwner};
    std::atomic<uint32_t> waiters{0};
    uint32_t depth = 0;
    PlainLock plain_lock;
#ifdef NXEMU_CHECK_LOCK_ORDER
    const char* name;
#endif
};

/// Locks both without a fixed order, like std::lock. The one of MSVC and libc++ yields the time
/// slice each time the second mutex is busy, and a loaded CPU can take milliseconds to give it back.
inline void LockBoth(RecursiveMutex& first, RecursiveMutex& second) {
    while (true) {
        first.lock();
        if (second.try_lock()) {
            return;
        }
        first.unlock();
        // Wait for the busy one: lock() spins, then sleeps until its holder releases it
        second.lock();
        if (first.try_lock()) {
            return;
        }
        second.unlock();
    }
}

class ScopedLockBoth {
public:
    explicit ScopedLockBoth(RecursiveMutex& first_, RecursiveMutex& second_)
        : first{first_}, second{second_} {
        LockBoth(first, second);
    }
    ~ScopedLockBoth() {
        second.unlock();
        first.unlock();
    }
    ScopedLockBoth(const ScopedLockBoth&) = delete;
    ScopedLockBoth& operator=(const ScopedLockBoth&) = delete;

private:
    RecursiveMutex& first;
    RecursiveMutex& second;
};

} // namespace Common
