#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#include "core/core_timing.h"
#include "os_settings.h"

#if defined(_M_X64) || defined(__x86_64__) || defined(ARCHITECTURE_x86_64)
#include "common/x64/cpu_detect.h"
#include <cstdint>
#include "nxemu-os/core/x64/cpu_wait.h"
#endif

OSSettings osSettings{};

namespace {

void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void TestLowPowerMicroSleepFlag() {
#if defined(_M_X64) || defined(__x86_64__) || defined(ARCHITECTURE_x86_64)
    const Common::CPUCaps& caps = Common::GetCPUCaps();
    const bool expected = caps.waitpkg || caps.monitorx;
    Require(Common::X64::HasLowPowerMicroSleep() == expected,
            "HasLowPowerMicroSleep() must match waitpkg || monitorx");
#endif
}

void TestTimerSleep() {
    using Core::Timing::TimerSleepNs;
    constexpr int64_t margin = 50'000;
    constexpr int64_t precise_margin = 500'000;
    Require(TimerSleepNs(140'000, margin, std::nullopt, precise_margin) == 90'000,
            "The thread must sleep before a close event that is not precise");
    Require(TimerSleepNs(40'000, margin, std::nullopt, precise_margin) <= 0,
            "The thread must not sleep past an event");
    Require(TimerSleepNs(3'000'000, margin, 3'000'000, precise_margin) == 2'500'000,
            "The thread must wake up early for a precise event");
    Require(TimerSleepNs(300'000, margin, 700'000, precise_margin) == 200'000,
            "A precise event behind the next one must shorten the sleep");
    Require(TimerSleepNs(300'000, margin, 400'000, precise_margin) <= 0,
            "The thread must stay awake when a precise event is close");
    Require(TimerSleepNs(300'000, margin, 9'000'000, precise_margin) == 250'000,
            "A far precise event must not change the sleep");
}

void RunCoreTimingScenario(bool allow_cpu_hle) {
    osSettings.cpu_hle_synchronization = allow_cpu_hle;

    Core::Timing::CoreTiming timing;
    timing.SetMulticore(true);
#ifdef _WIN32
    timing.SetTimerResolutionNs(std::chrono::microseconds{500});
#endif
    timing.Initialize([] {}, allow_cpu_hle, false);
    timing.Pause(false);

    // 1. Periodic 140 us events fire reliably without stalling.
    {
        std::mutex m;
        std::condition_variable cv;
        int fired = 0;
        constexpr int target = 15;
        std::shared_ptr<Core::Timing::EventType> evt = Core::Timing::CreateEvent(
            "Periodic140us",
            [&](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                std::scoped_lock lk{m};
                ++fired;
                if (fired >= target) {
                    cv.notify_one();
                    return std::nullopt;
                }
                return std::chrono::microseconds{140};
            });
        timing.ScheduleLoopingEvent(std::chrono::microseconds{140},
                                    std::chrono::microseconds{140}, evt);

        std::unique_lock lk{m};
        const bool ok = cv.wait_for(lk, std::chrono::seconds{2}, [&] { return fired >= target; });
        // The event keeps firing: its callback, run under the timing lock that a waiting
        // unschedule takes, would block on m.
        lk.unlock();
        Require(ok, "Periodic 140us CoreTiming events did not fire in time");
        timing.UnscheduleEvent(evt, Core::Timing::UnscheduleEventType::Wait);
    }

    // 2. RescheduleEvent moving a far-future event earlier wakes HostTiming promptly.
    {
        std::mutex m;
        std::condition_variable cv;
        bool fired = false;
        std::shared_ptr<Core::Timing::EventType> evt = Core::Timing::CreateEvent(
            "RescheduleEarly",
            [&](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                std::scoped_lock lk{m};
                fired = true;
                cv.notify_one();
                return std::nullopt;
            });
        timing.ScheduleEvent(std::chrono::seconds{5}, evt);
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        timing.RescheduleEvent(std::chrono::microseconds{500}, evt);

        std::unique_lock lk{m};
        const bool ok = cv.wait_for(lk, std::chrono::milliseconds{500}, [&] { return fired; });
        Require(ok, "RescheduleEvent failed to wake HostTiming for earlier deadline");
    }

    // 3. Compilation freeze/unfreeze handshake on shared CPU clock wakes cleanly without deadlock.
    if (allow_cpu_hle) {
        std::mutex m;
        std::condition_variable cv;
        bool fired = false;
        std::shared_ptr<Core::Timing::EventType> evt = Core::Timing::CreateEvent(
            "AfterCompile",
            [&](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                std::scoped_lock lk{m};
                fired = true;
                cv.notify_one();
                return std::nullopt;
            });

        timing.SetCpuRunnableMask(1U);
        timing.BeginCpuRun(0);
        timing.CpuCompilation(0, true);
        timing.ScheduleEvent(std::chrono::milliseconds{1}, evt);

        // While core 0 is compiling, the shared clock is frozen before the deadline.
        std::this_thread::sleep_for(std::chrono::milliseconds{15});
        {
            std::scoped_lock lk{m};
            Require(!fired, "Event fired while shared CPU clock was frozen by compilation");
        }

        // Ending compilation must wake HostTiming cleanly via compilation_wait_guard.
        timing.CpuCompilation(0, false);
        {
            std::unique_lock lk{m};
            const bool ok =
                cv.wait_for(lk, std::chrono::milliseconds{500}, [&] { return fired; });
            Require(ok, "Event did not wake after CpuCompilation(0, false)");
        }
        timing.EndCpuRun(0);
        timing.SetCpuRunnableMask(0U);
    }

    timing.SyncPause(true);
    timing.SyncPause(false);
    timing.ClearPendingEvents();
}

void TestYieldScheduleCountProtocol() {
    // Mirrors KProcess::m_schedule_count + KScheduler::Yield* lock-free fast path.
    struct ProcessScheduleState {
        std::mutex sched_lock;
        std::atomic<int64_t> schedule_count{0};
        std::atomic<uint64_t> lock_acquisitions{0};

        int64_t GetScheduledCount() const {
            return schedule_count.load(std::memory_order_acquire);
        }
        void IncrementScheduledCountLocked() {
            schedule_count.store(schedule_count.load(std::memory_order_relaxed) + 1,
                                 std::memory_order_release);
        }
    };

    ProcessScheduleState proc;
    constexpr int num_cores = 4;
    constexpr int yields_per_core = 50'000;

    // Phase 1: 4 cores doing repeated no-op yields must NOT invalidate each other.
    {
        std::vector<std::thread> workers;
        for (int c = 0; c < num_cores; ++c) {
            workers.emplace_back([&] {
                int64_t thread_yield_count = -1;
                for (int i = 0; i < yields_per_core; ++i) {
                    if (thread_yield_count == proc.GetScheduledCount()) {
                        continue;
                    }
                    std::scoped_lock lk{proc.sched_lock};
                    proc.lock_acquisitions.fetch_add(1, std::memory_order_relaxed);
                    if (thread_yield_count == proc.GetScheduledCount()) {
                        continue;
                    }
                    // No other runnable thread: record count WITHOUT bumping schedule_count.
                    thread_yield_count = proc.GetScheduledCount();
                }
            });
        }
        for (std::thread& t : workers) {
            t.join();
        }
        Require(proc.GetScheduledCount() == 0,
                "No-op yields must not increment process schedule_count");
        Require(proc.lock_acquisitions.load() == num_cores,
                "Each core should take the scheduler lock exactly once for repeated no-op yields");
    }

    // Phase 2: Real schedule changes must invalidate every yielding thread's fast path.
    {
        std::atomic<bool> done{false};
        std::atomic<int64_t> observed_max[num_cores]{};
        std::vector<std::thread> workers;
        for (int c = 0; c < num_cores; ++c) {
            workers.emplace_back([&, c] {
                int64_t thread_yield_count = -1;
                while (!done.load(std::memory_order_acquire)) {
                    if (thread_yield_count == proc.GetScheduledCount()) {
                        continue;
                    }
                    std::scoped_lock lk{proc.sched_lock};
                    if (thread_yield_count == proc.GetScheduledCount()) {
                        continue;
                    }
                    thread_yield_count = proc.GetScheduledCount();
                    observed_max[c].store(thread_yield_count, std::memory_order_release);
                }
                // One final check after done is set.
                if (thread_yield_count != proc.GetScheduledCount()) {
                    std::scoped_lock lk{proc.sched_lock};
                    thread_yield_count = proc.GetScheduledCount();
                    observed_max[c].store(thread_yield_count, std::memory_order_release);
                }
            });
        }

        constexpr int transitions = 200;
        for (int i = 0; i < transitions; ++i) {
            {
                std::scoped_lock lk{proc.sched_lock};
                proc.IncrementScheduledCountLocked();
            }
            if ((i & 15) == 0) {
                std::this_thread::yield();
            }
        }
        done.store(true, std::memory_order_release);
        for (std::thread& t : workers) {
            t.join();
        }
        for (int c = 0; c < num_cores; ++c) {
            Require(observed_max[c].load() == transitions,
                    "Every yielding thread must observe the latest schedule_count after transitions");
        }
    }
}

} // namespace

int main() {
    TestLowPowerMicroSleepFlag();
    TestTimerSleep();
    RunCoreTimingScenario(true);
    RunCoreTimingScenario(false);
    TestYieldScheduleCountProtocol();
    std::printf("os_timing_yield tests passed\n");
    return 0;
}
