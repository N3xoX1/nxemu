// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdint>

#include "common/spin_lock.h"
#include "yuzu_video_core/address_types.h"

namespace VideoCommon {

/// Copies a readback to guest memory without the mutex of its cache: large copies would hold up the
/// GPU thread, which takes that mutex for each draw. Only what overwrites the same bytes waits.
class ReadbackPublication {
public:
    /// Calls copy() for the range with the mutex released. The caller holds it, and only one thread
    /// publishes at a time. What another thread cancelled meanwhile is the caller's to check again.
    template <typename Mutex, typename Func>
    void Run(Mutex& mutex, DAddr addr, uint64_t size, Func&& copy) {
        begin = addr;
        end = addr + size;
        running.store(true, std::memory_order_release);
        mutex.unlock();
        copy();
        // Before the mutex: a waiting thread holds it
        running.store(false, std::memory_order_release);
        mutex.lock();
    }

    [[nodiscard]] bool Active() const noexcept {
        return running.load(std::memory_order_acquire);
    }

    /// Waits for a copy to the range, before newer bytes go there. The caller holds the mutex.
    void Wait(DAddr addr, uint64_t size) const noexcept {
        if (size == 0 || addr >= end || begin >= addr + size) {
            return;
        }
        while (running.load(std::memory_order_acquire)) {
            Common::ThreadPause();
        }
    }

private:
    /// Guarded by the mutex
    DAddr begin{};
    DAddr end{};
    std::atomic<bool> running{false};
};

} // namespace VideoCommon
