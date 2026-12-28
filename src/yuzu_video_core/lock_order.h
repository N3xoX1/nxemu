// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>

// Finds deadlocks that did not happen. Built with NXEMU_CHECK_LOCK_ORDER, each named lock
// remembers which locks a thread held while it asked for this one. Two threads can block each
// other when these orders make a cycle, even if they never met in this run. Locks of one name
// share one place in the order. A try_lock never blocks, so it adds no order.
// NXEMU_LOCK_REPORT=1 also writes the orders seen and the time spent waiting for each lock.
//
// Without the option all of this compiles to the plain standard locks.

namespace Common {

namespace LockOrder {
#ifdef NXEMU_CHECK_LOCK_ORDER
/// Tells the cycles found. Each pair of names is reported once.
using Reporter = void (*)(const char* cycle);
/// Replaces the reporter, which writes to the error stream. For tests.
void SetReporter(Reporter reporter);

/// The thread is about to block until the holder of this lock, or of this role, releases it
void Wait(const void* lock, const char* name);
void Take(const void* lock, const char* name);
void Release(const void* lock);
#else
inline void Wait(const void*, const char*) {}
inline void Take(const void*, const char*) {}
inline void Release(const void*) {}
#endif

/// What a thread is for as long as this lives, for the threads that wait for its work
class Role {
public:
    Role(const void* owner_, const char* name) : owner{owner_} {
        Take(owner, name);
    }
    ~Role() {
        Release(owner);
    }
    Role(const Role&) = delete;
    Role& operator=(const Role&) = delete;

private:
    const void* owner;
};

/// Roles
constexpr const char* GpuExecution = "GPU execution";
constexpr const char* FenceThread = "fence thread";
constexpr const char* Recorder = "recorder";
} // namespace LockOrder

/// A standard lock with a name for the check of the lock order. A std::unique_lock<Base> on it,
/// as a condition variable needs, still works and is not checked.
template <typename Base>
class NamedLock : public Base {
public:
#ifdef NXEMU_CHECK_LOCK_ORDER
    explicit NamedLock(const char* name_) : name{name_} {}

    void lock() {
        LockOrder::Wait(this, name);
        Base::lock();
        LockOrder::Take(this, name);
    }
    bool try_lock() {
        if (!Base::try_lock()) {
            return false;
        }
        LockOrder::Take(this, name);
        return true;
    }
    void unlock() {
        LockOrder::Release(this);
        Base::unlock();
    }

private:
    const char* name;
#else
    explicit NamedLock(const char*) {}
#endif
};

using NamedMutex = NamedLock<std::mutex>;
using NamedRecursiveMutex = NamedLock<std::recursive_mutex>;

} // namespace Common
