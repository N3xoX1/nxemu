// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/frame_log.h"

#include <atomic>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#if defined(_M_X64)
#include <intrin.h>
#endif
#else
#include <ctime>
#endif

#include "module_common/log.h"
#include "yuzu_video_core/rasterizer_interface.h"

namespace VideoCommon::FrameLog {
namespace {

using Clock = FrameJournal::Clock;
using Duration = FrameJournal::Duration;

/// CPU time of the calling thread between two calls
class RunningTime {
public:
    std::optional<Duration> Take([[maybe_unused]] Clock::time_point now) {
#if defined(_WIN32) && defined(_M_X64)
        // GetThreadTimes only moves every 15.6 ms. The cycles of a thread are the ones of the time
        // stamp counter, whose rate is measured since the first frame.
        ULONG64 thread_cycles{};
        if (!QueryThreadCycleTime(GetCurrentThread(), &thread_cycles)) {
            return std::nullopt;
        }
        const uint64_t counter = __rdtsc();
        const uint64_t cycles = thread_cycles - std::exchange(last, thread_cycles);
        if (first_counter == 0) {
            first_counter = counter;
            first_time = now;
            return std::nullopt;
        }
        const double rate = std::chrono::duration<double, Duration::period>(now - first_time).count() /
                            static_cast<double>(counter - first_counter);
        return Duration{static_cast<Duration::rep>(static_cast<double>(cycles) * rate)};
#elif defined(CLOCK_THREAD_CPUTIME_ID)
        timespec time{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0) {
            return std::nullopt;
        }
        const uint64_t total = static_cast<uint64_t>(time.tv_sec) * 1'000'000'000 +
                               static_cast<uint64_t>(time.tv_nsec);
        const uint64_t previous = std::exchange(last, total);
        if (std::exchange(first_time, now) == Clock::time_point{}) {
            return std::nullopt;
        }
        return std::chrono::duration_cast<Duration>(std::chrono::nanoseconds{total - previous});
#else
        return std::nullopt;
#endif
    }

private:
    [[maybe_unused]] uint64_t last{};
    [[maybe_unused]] uint64_t first_counter{};
    [[maybe_unused]] Clock::time_point first_time{};
};

/// Only the GPU thread uses these
FrameJournal journal;
RunningTime running_time;
Duration decoded_before_wait{};

std::atomic<Duration::rep> recorder_shaders{};
/// Time spent decoding, and when the decoding in progress began (0 when idle)
std::atomic<Duration::rep> decoded{};
std::atomic<Duration::rep> decode_begin{};

Duration Decoded(Clock::time_point now) {
    Duration::rep begin = decode_begin.load(std::memory_order_acquire);
    while (true) {
        const Duration done{decoded.load(std::memory_order_acquire)};
        // Decoding that ends between the two reads would count twice
        const Duration::rep still = decode_begin.load(std::memory_order_acquire);
        if (still == begin) {
            return begin == 0 ? done : done + (now.time_since_epoch() - Duration{begin});
        }
        begin = still;
    }
}

bool InGpuThread() {
    return VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw;
}

} // Anonymous namespace

void Begin(FrameTime part) {
    if (!InGpuThread()) {
        return;
    }
    const Clock::time_point now = Clock::now();
    if (part == FrameTime::Game) {
        decoded_before_wait = Decoded(now);
    }
    journal.Begin(part, now);
}

void End(FrameTime part) {
    if (!InGpuThread()) {
        return;
    }
    const Clock::time_point now = Clock::now();
    journal.End(part, now,
                part == FrameTime::Game ? Decoded(now) - decoded_before_wait : Duration{});
}

void EndFrame() {
    if (!enabled || !InGpuThread()) {
        return;
    }
    const Clock::time_point now = Clock::now();
    const Duration shaders{recorder_shaders.exchange(0, std::memory_order_relaxed)};
    if (const std::string text = journal.Frame(now, running_time.Take(now), shaders); !text.empty()) {
        LOG_INFO(HW_GPU, "{}", text);
    }
}

void BeginDecode() {
    decode_begin.store(Clock::now().time_since_epoch().count(), std::memory_order_release);
}

void EndDecode() {
    const Duration::rep begin = decode_begin.exchange(0, std::memory_order_acq_rel);
    decoded.fetch_add(Clock::now().time_since_epoch().count() - begin, std::memory_order_release);
}

void AddRecorderShaders(Duration duration) {
    // Metal can wait for a shader on the GPU thread, where it is already a part of the frame
    if (!InGpuThread()) {
        recorder_shaders.fetch_add(duration.count(), std::memory_order_relaxed);
    }
}

} // namespace VideoCommon::FrameLog
