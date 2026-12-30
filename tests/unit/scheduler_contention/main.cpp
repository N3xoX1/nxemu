// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include "common/spin_lock.h"

int main() {
    Common::SpinLock lock;
    std::atomic<bool> cancel{false};
    std::atomic<bool> ready{false};
    bool acquired = false;
    lock.lock();
    std::thread waiter{[&] {
        ready.store(true);
        acquired = lock.lock_or_cancel(cancel);
    }};
    while (!ready.load()) {
        std::this_thread::yield();
    }
    cancel.store(true);
    // Joining before release catches a waiter that misses a reschedule on a dead context.
    waiter.join();
    if (acquired || lock.try_lock()) {
        return 1;
    }
    lock.unlock();

    // An uncontended acquisition still succeeds. The scheduler rechecks after switching.
    if (!lock.lock_or_cancel(cancel)) {
        return 2;
    }
    lock.unlock();
    cancel.store(false);
    constexpr int cycles = 50000;
    std::array<std::thread, 4> workers;
    int count = 0;
    for (std::thread& worker : workers) {
        worker = std::thread{[&] {
            for (int i = 0; i < cycles; ++i) {
                if (i % 2 == 0) {
                    if (!lock.lock_or_cancel(cancel)) {
                        return;
                    }
                    ++count;
                    lock.unlock();
                } else {
                    std::lock_guard guard{lock};
                    ++count;
                }
            }
        }};
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
    std::printf("Protected increments: %d\n", count);
    return count == cycles * static_cast<int>(workers.size()) ? 0 : 3;
}
