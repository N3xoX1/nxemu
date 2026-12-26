// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>

#include "common/thread.h"
#include <cstdint>

namespace Tegra::Texture {

/// Helper threads for the large texture uploads of the thread that owns this object. The owner
/// works too and returns once every part is done, so the uploads keep their order.
/// Keep it in the normal body of the thread's function: joining from a DLL's TLS destructor
/// deadlocks on the Windows loader lock.
class UnswizzleWorkers {
public:
    UnswizzleWorkers() : previous{current} {
        current = this;
    }

    ~UnswizzleWorkers() {
        current = previous;
        {
            std::scoped_lock lock{mutex};
            stopping = true;
        }
        wake.notify_all();
        for (std::thread& worker : workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    UnswizzleWorkers(const UnswizzleWorkers&) = delete;
    UnswizzleWorkers& operator=(const UnswizzleWorkers&) = delete;

    /// Null on the threads that have no helpers
    static UnswizzleWorkers* Current() noexcept {
        return current;
    }

    /// Calls func(index) once for each index below count, on this thread and the helpers
    template <typename Func>
    void Run(uint32_t count, const Func& func) {
        Start();
        {
            std::scoped_lock lock{mutex};
            next.store(0, std::memory_order_relaxed);
            job = {[](const void* context, uint32_t index) { (*static_cast<const Func*>(context))(index); },
                   &func, count};
            ++generation;
        }
        wake.notify_all();
        Work(job);
        // A helper that wakes up from here on finds no job
        std::unique_lock lock{mutex};
        job = {};
        done.wait(lock, [this] { return active == 0; });
    }

private:
    static constexpr uint32_t MAX_HELPERS = 3;

    struct Job {
        void (*invoke)(const void*, uint32_t){};
        const void* context{};
        uint32_t count{};
    };

    void Start() {
        if (started) {
            return;
        }
        started = true;
        // Same rule as the readback copies: small CPUs keep their threads for the emulated cores
        const uint32_t cpus = std::thread::hardware_concurrency();
        const uint32_t helpers = cpus >= 8 ? MAX_HELPERS : cpus >= 4 ? 1 : 0;
        try {
            for (uint32_t index = 0; index < helpers; ++index) {
                workers[index] = std::thread{[this] { RunWorker(); }};
            }
        } catch (const std::system_error&) {
            // The owner does the work of the missing helpers
        }
    }

    void Work(const Job& work) {
        for (uint32_t index = next.fetch_add(1, std::memory_order_relaxed); index < work.count;
             index = next.fetch_add(1, std::memory_order_relaxed)) {
            work.invoke(work.context, index);
        }
    }

    void RunWorker() {
        Common::SetCurrentThreadName("GPUUnswizzle");
        // The GPU thread waits for them
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        uint64_t seen = 0;
        std::unique_lock lock{mutex};
        while (true) {
            wake.wait(lock, [&] { return stopping || generation != seen; });
            if (stopping) {
                return;
            }
            seen = generation;
            const Job work = job;
            if (work.invoke == nullptr) {
                continue;
            }
            ++active;
            lock.unlock();
            Work(work);
            lock.lock();
            if (--active == 0) {
                done.notify_one();
            }
        }
    }

    static inline thread_local UnswizzleWorkers* current{};

    UnswizzleWorkers* const previous;
    bool started{};
    std::array<std::thread, MAX_HELPERS> workers;
    std::atomic<uint32_t> next{};
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable done;
    Job job;
    uint64_t generation{};
    uint32_t active{};
    bool stopping{};
};

} // namespace Tegra::Texture
