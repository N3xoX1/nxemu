// SPDX-License-Identifier: GPL-2.0-or-later

// Objects one thread makes and another gives back.

#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "yuzu_video_core/query_cache/object_pool.h"

int main() {
    unsigned failures{};
    const auto check = [&](bool ok, const char* label) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    };
    struct Report {
        int value{};
        std::shared_ptr<int> held;
    };
    {
        VideoCommon::ObjectPool<Report> pool;
        const std::shared_ptr<int> held = std::make_shared<int>(1);
        Report* const first = pool.Acquire({1, held});
        Report* const second = pool.Acquire({2, nullptr});
        check(first != second && first->value == 1 && second->value == 2, "objects are apart");
        check(held.use_count() == 2, "the object holds its members");
        pool.Release(first);
        check(held.use_count() == 1, "a released object holds nothing");
        check(second->value == 2, "the others stay where they are");
        check(pool.Acquire({3, nullptr}) == first && first->value == 3, "storage is used again");
    }
    {
        VideoCommon::ObjectPool<Report> pool;
        constexpr int Count = 200000;
        std::vector<std::atomic<Report*>> slots(64);
        std::atomic<bool> wrong{};
        std::jthread consumer([&] {
            for (int i = 0; i < Count; ++i) {
                std::atomic<Report*>& slot = slots[static_cast<size_t>(i) % slots.size()];
                Report* report{};
                while ((report = slot.exchange(nullptr, std::memory_order_acquire)) == nullptr) {
                    std::this_thread::yield();
                }
                if (report->value != i) {
                    wrong = true;
                }
                pool.Release(report);
            }
        });
        for (int i = 0; i < Count; ++i) {
            std::atomic<Report*>& slot = slots[static_cast<size_t>(i) % slots.size()];
            while (slot.load(std::memory_order_relaxed) != nullptr) {
                std::this_thread::yield();
            }
            slot.store(pool.Acquire({i, nullptr}), std::memory_order_release);
        }
        consumer.join();
        check(!wrong, "a report in flight is never given to another");
    }
    return failures ? 1 : 0;
}
