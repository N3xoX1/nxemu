// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace PairedBench {
using Clock = std::chrono::steady_clock;

inline void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", message);
        std::exit(1);
    }
}

template <class Before, class After>
void Compare(const char* name, size_t count, size_t operations, Before before, After after) {
    const std::invoke_result_t<Before&> expected = before();
    Check(expected == after(), name);
    std::array<double, 9> old_ns{}, new_ns{};
    auto time = [&](auto& fn) {
        const Clock::time_point start = Clock::now();
        const std::invoke_result_t<Before&> sum = fn();
        const Clock::duration elapsed = Clock::now() - start;
        Check(sum == expected, name);
        return std::chrono::duration<double, std::nano>(elapsed).count() / operations;
    };
    for (size_t i = 0; i < old_ns.size(); ++i) {
        if (i % 2) {
            new_ns[i] = time(after);
            old_ns[i] = time(before);
        } else {
            old_ns[i] = time(before);
            new_ns[i] = time(after);
        }
    }
    std::sort(old_ns.begin(), old_ns.end());
    std::sort(new_ns.begin(), new_ns.end());
    std::printf("%s,%zu,%.3f,%.3f,%.3f,%llu\n", name, count, old_ns[4], new_ns[4],
                old_ns[4] / new_ns[4], static_cast<unsigned long long>(expected));
}

} // namespace PairedBench
