// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <boost/heap/fibonacci_heap.hpp>

#include <cstdint>
#include "common/thread.h"
#include "core/wall_clock.h"

#include <nxemu-module-spec/cpu.h>
#include "core/shared_cpu_clock.h"
#include "core/storage_read_bus.h"
#include "nxemu-module-spec/base.h"

namespace Core::Timing {

/// A callback that may be scheduled for a particular core timing event.
using TimedCallback = std::function<std::optional<std::chrono::nanoseconds>(
    int64_t time, std::chrono::nanoseconds ns_late)>;

/// Contains the characteristics of a particular event.
struct EventType {
    explicit EventType(TimedCallback&& callback_, std::string&& name_)
        : callback{std::move(callback_)}, name{std::move(name_)}, sequence_number{0} {}

    /// The event's callback function.
    TimedCallback callback;
    /// A pointer to the name of the event.
    const std::string name;
    /// A monotonic sequence number, incremented when this event is
    /// changed externally.
    size_t sequence_number;
    /// Late by a fraction of a millisecond, this event would be seen on screen: the timing thread
    /// stays awake just before it. Before the other events it sleeps, and leaves its core free.
    std::atomic<bool> precise{false};
};

/// How long the timing thread can sleep before the next event, 0 or less to stay awake. The margins
/// are how much earlier than the event it wakes up.
constexpr int64_t TimerSleepNs(int64_t wait_ns, int64_t margin_ns, std::optional<int64_t> precise_wait_ns,
                               int64_t precise_margin_ns) {
    const int64_t sleep_ns = wait_ns - margin_ns;
    return precise_wait_ns ? std::min(sleep_ns, *precise_wait_ns - precise_margin_ns) : sleep_ns;
}

enum class UnscheduleEventType {
    Wait,
    NoWait,
};

/**
 * This is a system to schedule events into the emulated machine's future. Time is measured
 * in main CPU clock cycles.
 *
 * To schedule an event, you first have to register its type. This is where you pass in the
 * callback. You then schedule events using the type ID you get back.
 *
 * The int64_t ns_late that the callbacks get is how many ns late it was.
 * So to schedule a new event on a regular basis:
 * inside callback:
 *   ScheduleEvent(period_in_ns - ns_late, callback, "whatever")
 */
class CoreTiming :
    public ICoreTiming
{
public:
    CoreTiming();
    ~CoreTiming();

    CoreTiming(const CoreTiming&) = delete;
    CoreTiming(CoreTiming&&) = delete;

    CoreTiming& operator=(const CoreTiming&) = delete;
    CoreTiming& operator=(CoreTiming&&) = delete;

    /// CoreTiming begins at the boundary of timing slice -1. An initial call to Advance() is
    /// required to end slice - 1 and start slice 0 before the first cycle of code is executed.
    // NCE reads the native ARM counter directly; its HLE deadlines must use
    // that same time domain rather than the JIT-adjusted shared CPU clock.
    void Initialize(std::function<void()>&& on_thread_init_, bool allow_cpu_hle = true,
                    bool native_cpu_clock = false);

    /// Clear all pending events. This should ONLY be done on exit.
    void ClearPendingEvents();

    /// Sets if emulation is multicore or single core, must be set before Initialize
    void SetMulticore(bool is_multicore_) {
        is_multicore = is_multicore_;
    }

    /// Pauses/Unpauses the execution of the timer thread.
    void Pause(bool is_paused);

    /// Pauses/Unpauses the execution of the timer thread and waits until paused.
    void SyncPause(bool is_paused);

    /// Moves the guest time, also back, and every pending event with it. Only while paused.
    void SetTime(std::chrono::nanoseconds time);

    /// Whether the guest reads the clock of the host directly, and adds NativeClockOffset.
    bool UsesNativeCpuClock() const {
        return cpu_hle_native_clock.load(std::memory_order_relaxed);
    }

    /// Checks if core timing is running.
    bool IsRunning() const;

    /// Checks if the timer thread has started.
    bool HasStarted() const {
        return has_started;
    }

    /// Checks if there are any pending time events.
    bool HasPendingEvents() const;

    /// Schedules an event in core timing
    void ScheduleEvent(std::chrono::nanoseconds ns_into_future,
                       const std::shared_ptr<EventType>& event_type, bool absolute_time = false);

    /// Schedules an event which will automatically re-schedule itself with the given time, until
    /// unscheduled
    void ScheduleLoopingEvent(std::chrono::nanoseconds start_time,
                              std::chrono::nanoseconds resched_time,
                              const std::shared_ptr<EventType>& event_type,
                              bool absolute_time = false);

    /// Moves an event to a new time, scheduling it if it is not queued. Wakes the timing thread
    /// only when the event becomes the earliest one.
    void RescheduleEvent(std::chrono::nanoseconds ns_into_future,
                         const std::shared_ptr<EventType>& event_type, bool absolute_time = false);

    void UnscheduleEvent(const std::shared_ptr<EventType>& event_type,
                         UnscheduleEventType type = UnscheduleEventType::Wait);

    void AddTicks(uint64_t ticks_to_add) override;

    void ResetTicks();

    void Idle();

    int64_t GetDowncount() const override
    {
        return downcount;
    }

    /// Gives the game another time to read, which stays until the next call. The timers and what waits
    /// for them keep to the host. Without a value the time goes on from there.
    void SetGameTime(std::optional<std::chrono::nanoseconds> time);

    /// Returns the time that the game reads, which is the global time unless it was given another one.
    std::chrono::nanoseconds GetGameTimeNs() const;

    /// How far that time is from the global time, to keep it in a save state. To set it ends SetGameTime.
    std::chrono::nanoseconds GameTimeOffset() const;
    void SetGameTimeOffset(std::chrono::nanoseconds offset);

    /// Returns the current CNTPCT tick value.
    uint64_t GetClockTicks() const override;

    uint64_t NativeClockOffset() const override {
        return native_clock_offset.load(std::memory_order_relaxed);
    }
    void BeginCpuRun(uint32_t core) override;
    void EndCpuRun(uint32_t core) override;
    bool CpuHleSynchronizationEnabled() const override;
    void CpuCompilation(uint32_t core, bool compiling) override;
    void SetCpuRunnableMask(uint32_t mask);
    void DisableCpuHleSynchronization(const char* reason = "execution-time measurement failed");
    bool CpuHleSynchronizationFailed() const { return cpu_hle_failed.load(std::memory_order_acquire); }

    /// Returns the current GPU tick value.
    uint64_t GetGPUTicks() const;

    /// Returns current time in microseconds.
    std::chrono::microseconds GetGlobalTimeUs() const;

    /// Returns current time in nanoseconds.
    std::chrono::nanoseconds GetGlobalTimeNs() const;
    /// Host nanoseconds the timer thread should wait to reach a guest-time deadline.
    int64_t WaitTimeNs(int64_t deadline) const;

    /// Checks for events manually and returns time in nanoseconds for next event, threadsafe.
    std::optional<int64_t> Advance();

#ifdef _WIN32
    void SetTimerResolutionNs(std::chrono::nanoseconds ns);
#endif

    // While a video is decoding, game content reads get game card pacing so a
    // streaming movie player reads at console speed (see StorageReadBus).
    uint64_t ReserveStorageRead(StorageReadDomain domain, uint64_t now, uint64_t bytes, bool video_decoding = false) {
        auto& bus = storage_read_buses.at(static_cast<size_t>(domain));
        if (video_decoding && domain == StorageReadDomain::Content) {
            return bus.Reserve(now, bytes, StorageReadBus::Profile::GameContent);
        }
        return bus.Reserve(now, bytes);
    }

private:
    static constexpr int64_t NoGameTime = -1;

    std::array<StorageReadBus, static_cast<size_t>(StorageReadDomain::Count)> storage_read_buses{
        StorageReadBus{}, StorageReadBus{}, StorageReadBus{StorageReadBus::Profile::SdSdr104}};
    struct Event;

    static void ThreadEntry(CoreTiming& instance);
    void ThreadLoop();
    void NotifyEvent();

    void Reset();
    bool UsesSharedCpuClock() const;

    std::unique_ptr<Common::WallClock> clock;
    SharedCpuClock shared_clock;
    std::atomic<bool> cpu_hle_native_clock{};
    // Device deadlines require a coherent guest clock even without HLE CPU charging.
    std::atomic<bool> shared_cpu_clock_enabled{};
    std::atomic<bool> cpu_hle_enabled{};
    std::atomic<bool> cpu_hle_failed{};
    std::atomic<int64_t> fallback_time_offset_ns{};
    std::atomic<uint64_t> native_clock_offset{};
    std::atomic<bool> game_time_set{};
    std::atomic<int64_t> game_time_ns{NoGameTime};
    std::atomic<int64_t> game_time_offset_ns{};
    std::mutex cpu_hle_transition_guard;
    std::mutex compilation_wait_guard;
    bool waiting_for_compilation{};
    int64_t compilation_wait_deadline{};

    int64_t global_timer = 0;

#ifdef _WIN32
    int64_t MaxTimerWaitMarginNs() const;

    class WindowsTimerWait;
    std::unique_ptr<WindowsTimerWait> windows_timer_wait;
    std::atomic<int64_t> timer_resolution_ns{1'000'000};
    int64_t timer_wait_margin_ns{1'000'000};
    /// When the next precise event is due, only used by the timing thread
    std::optional<int64_t> next_precise_time;
#endif

    using heap_t =
        boost::heap::fibonacci_heap<CoreTiming::Event, boost::heap::compare<std::greater<>>>;

    heap_t event_queue;
    uint64_t event_fifo_id = 0;

    Common::Event event{};
    Common::Event pause_event{};
    mutable std::mutex basic_lock;
    std::mutex advance_lock;
    std::unique_ptr<std::jthread> timer_thread;
    std::atomic<bool> paused{};
    std::atomic<bool> paused_set{};
    std::atomic<bool> wait_set{};
    std::atomic<bool> shutting_down{};
    std::atomic<bool> has_started{};
    std::function<void()> on_thread_init{};

    bool is_multicore{};
    int64_t pause_end_time{};

    /// Cycle timing
    uint64_t cpu_ticks{};
    int64_t downcount{};
};

/// Creates a core timing event with the given name and callback.
///
/// @param name     The name of the core timing event to create.
/// @param callback The callback to execute for the event.
///
/// @returns An EventType instance representing the created event.
///
std::shared_ptr<EventType> CreateEvent(std::string name, TimedCallback&& callback);

} // namespace Core::Timing
