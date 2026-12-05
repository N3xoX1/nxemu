// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#if defined(__linux__) && defined(__GLIBC__) && !defined(__ANDROID__)
#include <malloc.h>
#endif

#include "core/device_memory.h"
#include "hle/kernel/board/nintendo/nx/k_system_control.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/thread.h"

namespace Core {

#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64) || defined(__aarch64__)
constexpr size_t VirtualReserveSize = 1ULL << 38;
#else
constexpr size_t VirtualReserveSize = 1ULL << 39;
#endif

DeviceMemory::DeviceMemory()
    : buffer{Kernel::Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize(),
             VirtualReserveSize} {
#ifdef _WIN32
    // Kernel slab/boot allocations precede KMemoryManager's allocation tracking.
    // This commits a small bootstrap region when lazy commitment is enabled.
    constexpr size_t BootstrapSize = 64ULL << 20;
    buffer.CommitBackingRegion(0, std::min(buffer.BackingSize(), BootstrapSize));

    // Lichii #961: make zero-only guest pages leave the resident working set.
    // Enabled by default on Windows (NXEMU_ZERO_TRIM=0 disables it); wakes on bulk guest
    // memory transitions and settles before scanning through the permanent backing mapping.
    const char* const trim = std::getenv("NXEMU_ZERO_TRIM");
    if (trim == nullptr || std::strcmp(trim, "0") != 0) {
        buffer.SetTrimActivityCallback([this] { NotifyTrimActivity(); });
        memory_maintenance_thread =
            std::jthread([this](std::stop_token stop) { MaintainGuestMemory(stop); });
    }
#elif defined(__linux__) && defined(__GLIBC__) && !defined(__ANDROID__)
    // glibc malloc_trim can reduce RSS after pipeline and shader cache evictions,
    // but it takes allocator locks. Keep it opt-in until frame-time tests exist.
    const char* const trim = std::getenv("NXEMU_LINUX_HEAP_TRIM");
    if (trim != nullptr && std::strcmp(trim, "1") == 0) {
        memory_maintenance_thread =
            std::jthread([this](std::stop_token stop) { MaintainGuestMemory(stop); });
    }
#endif
}

DeviceMemory::~DeviceMemory() {
    buffer.SetTrimActivityCallback({});
    if (memory_maintenance_thread.joinable()) {
        memory_maintenance_thread.request_stop();
        memory_maintenance_thread.join();
    }
}

void DeviceMemory::NotifyTrimActivity() {
    if (!trim_requested.exchange(true, std::memory_order_release)) {
        std::scoped_lock lock{trim_wake_mutex};
        trim_wake_cv.notify_one();
    }
}

void DeviceMemory::MaintainGuestMemory(std::stop_token stop) {
#if defined(_WIN32) || (defined(__linux__) && defined(__GLIBC__) && !defined(__ANDROID__))
    using namespace std::chrono_literals;
    Common::SetCurrentThreadName("GuestMemoryTrim");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    const auto wait_or_stop = [&](std::chrono::milliseconds delay) {
        std::unique_lock lock{trim_wake_mutex};
        trim_wake_cv.wait_for(lock, stop, delay, [] { return false; });
        return stop.stop_requested();
    };
#ifdef _WIN32
    // Wait briefly for initial game boot and Vulkan guest-RAM import before the first pass.
    std::chrono::seconds next_wait = 8s;
    bool wait_for_event = false;
    // Back-to-back passes only while a burst of zero pages is still being found (boot, loading).
    // The game keeps clearing pages, so a steady stream must not keep the scanner running.
    constexpr int MaxRepeatPasses = 2;
    int repeat_passes = 0;
    auto last_pass = std::chrono::steady_clock::now();
    while (true) {
        if (wait_for_event) {
            bool woken_by_event = false;
            {
                std::unique_lock lock{trim_wake_mutex};
                woken_by_event = trim_wake_cv.wait_for(lock, stop, 300s, [this] {
                    return trim_requested.load(std::memory_order_acquire);
                });
            }
            if (stop.stop_requested()) {
                return;
            }
            if (woken_by_event && wait_or_stop(3s)) {
                return;
            }
            // At most one event-driven pass per minute: each pass holds the working set lock
            // while it reads it, which slows the page faults of the game threads.
            const auto since = std::chrono::steady_clock::now() - last_pass;
            if (since < 60s &&
                wait_or_stop(std::chrono::duration_cast<std::chrono::milliseconds>(60s - since))) {
                return;
            }
            repeat_passes = 0;
        } else if (wait_or_stop(next_wait)) {
            return;
        }
        // Lichii #1580: avoid competing with bulk guest map/unmap/protect.
        u64 previously_mapped = buffer.MappedBytes();
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (wait_or_stop(500ms)) {
                return;
            }
            const u64 mapped = buffer.MappedBytes();
            if (mapped - previously_mapped <= (u64{32} << 20)) {
                break;
            }
            previously_mapped = mapped;
        }
        trim_requested.store(false, std::memory_order_release);
        try {
            const auto start = std::chrono::steady_clock::now();
            const auto [resident, zeros] = buffer.TrimZeroPages();
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count();
            last_pass = std::chrono::steady_clock::now();
            if (zeros >= (size_t{64} << 20) && repeat_passes < MaxRepeatPasses) {
                ++repeat_passes;
                next_wait = 5s;
                wait_for_event = false;
                LOG_INFO(HW_Memory,
                         "Zero guest pages: {} MiB out of {} MiB resident, scanned in {} ms",
                         zeros >> 20, resident >> 20, elapsed);
            } else {
                if (zeros >= (size_t{64} << 20)) {
                    LOG_INFO(HW_Memory,
                             "Zero guest pages: {} MiB out of {} MiB resident, scanned in {} ms",
                             zeros >> 20, resident >> 20, elapsed);
                }
                wait_for_event = true;
            }
        } catch (const std::exception& e) {
            // Trimming is opportunistic; allocation pressure must never crash the game.
            next_wait = 300s;
            wait_for_event = false;
            LOG_WARNING(HW_Memory, "Skipping zero-page trim: {}", e.what());
        }
    }
#else
    while (true) {
        if (wait_or_stop(60s)) {
            return;
        }
        // glibc-safe operation; it can contend with other malloc callers,
        // hence the low-priority, opt-in background worker.
        malloc_trim(0);
    }
#endif
#else
    (void)stop;
#endif
}

} // namespace Core
