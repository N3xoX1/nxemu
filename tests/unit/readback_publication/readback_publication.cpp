// SPDX-License-Identifier: GPL-2.0-or-later

// Readbacks copied to guest memory without the cache mutex: a newer write to the same bytes waits for
// the copy, and everything else goes on during it.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "yuzu_video_core/buffer_cache/readback_publication.h"

namespace {

using VideoCommon::ReadbackPublication;

constexpr DAddr BASE = 0x1'0000'0000;

unsigned checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

void OthersGoOn() {
    std::mutex mutex;
    ReadbackPublication publication;
    std::atomic<bool> copying{};
    std::atomic<bool> finish{};
    std::atomic<bool> waited{};
    std::unique_lock lock{mutex};
    std::thread other{[&] {
        while (!copying.load()) {
            std::this_thread::yield();
        }
        {
            // The copy only ends once this thread took the mutex, and passed next to the range
            std::scoped_lock other_lock{mutex};
            publication.Wait(BASE - 0x1000, 0x1000);
            publication.Wait(BASE + 0x2000, 0x1000);
            publication.Wait(BASE, 0);
            publication.Wait(BASE + 0x1000, 0);
            finish.store(true);
            publication.Wait(BASE + 0x1FFF, 1);
            waited.store(!copying.load());
        }
    }};
    publication.Run(mutex, BASE, 0x2000, [&] {
        Check(publication.Active(), "a repeated store sees the publication during the copy");
        copying.store(true);
        while (!finish.load()) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        copying.store(false);
    });
    Check(!publication.Active(), "the fast path reopens after publication");
    Check(lock.owns_lock() && waited.load(), "an overlapping write waits for the copy, with the mutex");
    lock.unlock();
    other.join();
    std::scoped_lock again{mutex};
    publication.Wait(BASE, 0x2000);
}

/// As the buffer cache does: a write cancels what is left of the readback, then stores its bytes
void NewerBytesStay() {
    constexpr size_t SIZE = 256 * 1024;
    constexpr size_t PART = 16 * 1024;
    constexpr uint8_t READBACK = 1;
    constexpr uint8_t STORED = 2;
    const std::vector<uint8_t> staging(SIZE, READBACK);
    for (uint32_t round = 0; round < 300; ++round) {
        std::mutex mutex;
        ReadbackPublication publication;
        std::vector<uint8_t> guest(SIZE);
        std::vector<bool> cancelled(SIZE / PART);
        std::atomic<bool> started{};
        std::thread writer{[&] {
            while (!started.load()) {
            }
            for (size_t i = 0; i < 8; ++i) {
                const size_t part = (round * 7 + i * 5) % cancelled.size();
                {
                    std::scoped_lock lock{mutex};
                    publication.Wait(BASE + part * PART, PART);
                    cancelled[part] = true;
                }
                std::memset(guest.data() + part * PART, STORED, PART);
            }
        }};
        {
            std::unique_lock lock{mutex};
            started.store(true);
            for (size_t part = 0; part < cancelled.size(); ++part) {
                if (!cancelled[part]) {
                    publication.Run(mutex, BASE + part * PART, PART, [&] {
                        std::memcpy(guest.data() + part * PART, staging.data() + part * PART, PART);
                    });
                }
            }
        }
        writer.join();
        for (size_t i = 0; i < SIZE; ++i) {
            if (guest[i] != (cancelled[i / PART] ? STORED : READBACK)) {
                throw std::runtime_error("an older readback replaced newer bytes");
            }
        }
        ++checks;
    }
}

} // namespace

int main() {
    try {
        OthersGoOn();
        NewerBytesStay();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    std::printf("readback publication: %u checks\n", checks);
    return 0;
}
