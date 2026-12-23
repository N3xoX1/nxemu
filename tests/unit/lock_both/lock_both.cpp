// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Taking two locks in opposite orders, alone or nested, neither deadlocks nor loses exclusion.

#include <cstdio>
#include <thread>
#include <vector>

#include "yuzu_video_core/recursive_mutex.h"

int main() {
    constexpr int iterations = 50000;
    Common::RecursiveMutex a;
    Common::RecursiveMutex b;
    long count_a = 0;
    long count_b = 0;
    std::vector<std::thread> threads;
    for (int index = 0; index < 4; ++index) {
        threads.emplace_back([&, index] {
            for (int i = 0; i < iterations; ++i) {
                Common::RecursiveMutex& first = index % 2 == 0 ? a : b;
                Common::RecursiveMutex& second = index % 2 == 0 ? b : a;
                Common::ScopedLockBoth lock{first, second};
                Common::ScopedLockBoth nested{second, first};
                ++count_a;
                ++count_b;
            }
        });
    }
    threads.emplace_back([&] {
        for (int i = 0; i < iterations; ++i) {
            std::scoped_lock lock{a};
            ++count_a;
        }
    });
    threads.emplace_back([&] {
        for (int i = 0; i < iterations; ++i) {
            std::scoped_lock lock{b};
            ++count_b;
        }
    });
    for (std::thread& thread : threads) {
        thread.join();
    }
    if (count_a != 5L * iterations || count_b != 5L * iterations) {
        std::fprintf(stderr, "FAIL: %ld %ld\n", count_a, count_b);
        return 1;
    }
    std::puts("PASS: lock both");
}
