// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Guest code stores, then skips the write mark if the page has one already. The GPU side takes the
// mark, then copies the page. A processor may load the old mark before its store leaves the store
// buffer: the copy is old, the mark is gone, and the new data is never copied. The barrier between
// the two steps of the GPU side closes this. Run with "race" to see how often it happens without.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

#include "common/process_barrier.h"

namespace {
struct alignas(64) Line {
    std::atomic<std::uint32_t> value{};
};
Line data;
Line mark;
Line round_ready;
Line written;
Line collected;

/// Rounds in which the last store was neither copied nor marked
std::uint32_t LostStores(bool barrier, std::uint32_t rounds) {
    data.value = mark.value = round_ready.value = written.value = collected.value = 0;
    std::uint32_t lost = 0;
    std::thread guest{[rounds] {
        for (std::uint32_t round = 1; round <= rounds; ++round) {
            while (round_ready.value.load(std::memory_order_acquire) != round) {
            }
            data.value.store(round, std::memory_order_relaxed);
            // The guest code has no barrier here
            std::atomic_signal_fence(std::memory_order_seq_cst);
            if (mark.value.load(std::memory_order_relaxed) == 0) {
                mark.value.store(1, std::memory_order_relaxed);
            }
            written.value.store(round, std::memory_order_release);
        }
    }};
    for (std::uint32_t round = 1; round <= rounds; ++round) {
        mark.value.store(1, std::memory_order_relaxed);
        round_ready.value.store(round, std::memory_order_release);
        for (std::uint32_t delay = round % 64; delay != 0; --delay) {
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        mark.value.store(0, std::memory_order_seq_cst);
        if (barrier) {
            Common::ProcessMemoryBarrier();
        }
        const std::uint32_t copy = data.value.load(std::memory_order_acquire);
        while (written.value.load(std::memory_order_acquire) != round) {
        }
        if (copy != round && mark.value.load(std::memory_order_acquire) == 0) {
            ++lost;
        }
    }
    guest.join();
    return lost;
}
} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "race") == 0) {
        constexpr std::uint32_t rounds = 5'000'000;
        std::printf("without a barrier: %u of %u stores lost\n", LostStores(false, rounds), rounds);
        constexpr int calls = 100'000;
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        for (int i = 0; i < calls; ++i) {
            Common::ProcessMemoryBarrier();
        }
        const std::chrono::duration<double, std::micro> time = std::chrono::steady_clock::now() - start;
        std::printf("barrier: %.2f us\n", time.count() / calls);
    }
    if (!Common::ProcessMemoryBarrier()) {
        std::puts("SKIP: no barrier for the whole process on this system");
        return 0;
    }
    if (const std::uint32_t lost = LostStores(true, 300'000); lost != 0) {
        std::fprintf(stderr, "FAIL: %u stores lost behind the barrier\n", lost);
        return 1;
    }
    std::puts("PASS: process barrier");
}
