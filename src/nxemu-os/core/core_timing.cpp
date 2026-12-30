// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <mutex>
#include <string>
#include <tuple>
#include <boost/container/small_vector.hpp>
#include "core/hle_execution_time.h"
#include "os_settings.h"

#ifdef __linux__
#include <sys/prctl.h>
#endif

#ifdef _WIN32
#include <Windows.h>
#undef CreateEvent
#include "core/windows/timer_resolution.h"
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64)
#include "core/x64/cpu_wait.h"
#endif
#endif

#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "common/asserts.h"
#include "module_common/log.h"

namespace Core::Timing {

constexpr int64_t MAX_SLICE_LENGTH = 10000;

#ifdef _WIN32
// Short HLE completion deadlines must not keep HostTiming on a CPU while
// waiting. Both an earlier event and shutdown interrupt this one-shot wait.
class CoreTiming::WindowsTimerWait {
public:
    WindowsTimerWait() {
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_MODIFY_STATE | SYNCHRONIZE);
        wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~WindowsTimerWait() {
        if (timer) CloseHandle(timer);
        if (wake) CloseHandle(wake);
    }
    bool IsValid() const { return timer && wake; }
    void Notify() { SetEvent(wake); }
    bool WaitForNotification() { return WaitForSingleObject(wake, INFINITE) == WAIT_OBJECT_0; }
    // late_ns is how long after its due time the timer fired, or -1 if woken by Notify
    bool Wait(int64_t ns, int64_t& late_ns) {
        // Round up to the API's 100 ns units. The caller always rechecks the
        // emulated clock; a host timeout alone never makes an event due.
        LARGE_INTEGER due{.QuadPart = -(ns / 100 + (ns % 100 != 0))};
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) return false;
        const HANDLE handles[]{wake, timer};
        const DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        late_ns = result == WAIT_OBJECT_0 + 1
                      ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count() - ns
                      : -1;
        return result != WAIT_FAILED;
    }
private:
    HANDLE timer{}, wake{};
};

bool HasLowPowerMicroSleep() {
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64)
    return Common::X64::HasLowPowerMicroSleep();
#else
    return false;
#endif
}

constexpr int64_t min_timer_wait_margin_ns = 100'000;
constexpr int64_t max_busy_spin_margin_ns = 50'000;
#endif


std::shared_ptr<EventType> CreateEvent(std::string name, TimedCallback&& callback) {
    return std::make_shared<EventType>(std::move(callback), std::move(name));
}

struct CoreTiming::Event {
    int64_t time;
    uint64_t fifo_order;
    std::weak_ptr<EventType> type;
    int64_t reschedule_time;
    // Identity of the type for unscheduling, without locking the weak pointer of each event.
    const EventType* type_ptr{};
    heap_t::handle_type handle{};

    // Sort by time, unless the times are the same, in which case sort by
    // the order added to the queue
    friend bool operator>(const Event& left, const Event& right) {
        return std::tie(left.time, left.fifo_order) > std::tie(right.time, right.fifo_order);
    }

    friend bool operator<(const Event& left, const Event& right) {
        return std::tie(left.time, left.fifo_order) < std::tie(right.time, right.fifo_order);
    }
};

CoreTiming::CoreTiming() : clock{Common::CreateOptimalClock(osSettings.host_counter_frequency)} {}

CoreTiming::~CoreTiming() {
    Reset();
}

void CoreTiming::ThreadEntry(CoreTiming& instance) {
    static constexpr char name[] = "HostTiming";
    Common::SetCurrentThreadName(name);
#ifdef __ANDROID__
    Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
#else
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
#endif
#ifdef __linux__
    // Linux wakes a sleeping thread up to 50 us late by default, which delays every guest timer
    prctl(PR_SET_TIMERSLACK, 1UL);
#endif
    instance.on_thread_init();
    instance.ThreadLoop();
}

void CoreTiming::Initialize(std::function<void()>&& on_thread_init_, bool allow_cpu_hle,
                            bool native_cpu_clock) {
    Reset();
    for (auto& bus : storage_read_buses) bus.Reset();
    cpu_hle_native_clock.store(native_cpu_clock, std::memory_order_relaxed);
    on_thread_init = std::move(on_thread_init_);
    event_fifo_id = 0;
    shutting_down = false;
    cpu_ticks = 0;
    fallback_time_offset_ns.store(0, std::memory_order_relaxed);
    native_clock_offset.store(0, std::memory_order_relaxed);
    cpu_hle_failed.store(false, std::memory_order_relaxed);
    const bool shared_clock_supported = allow_cpu_hle && is_multicore && !native_cpu_clock;
    shared_cpu_clock_enabled.store(shared_clock_supported, std::memory_order_release);
    bool supported = false;
    bool counter_supported = false;
    if (osSettings.cpu_hle_synchronization && allow_cpu_hle && is_multicore)
        counter_supported = ReadNativeThreadTimeNs().has_value();
    supported = osSettings.cpu_hle_synchronization && allow_cpu_hle && is_multicore && counter_supported;
#ifdef _WIN32
    if (is_multicore) {
        windows_timer_wait = std::make_unique<WindowsTimerWait>();
        if (!windows_timer_wait->IsValid()) {
            windows_timer_wait.reset();
            supported = false;
            LOG_WARNING(Core, "High-resolution timer unavailable; using normal timing");
        }
    }
    timer_wait_margin_ns = MaxTimerWaitMarginNs();
#endif
    cpu_hle_enabled.store(osSettings.cpu_hle_synchronization && supported, std::memory_order_release);
    shared_clock.Reset(clock.get());
    LOG_INFO(Core, "Shared CPU clock: {}", UsesSharedCpuClock());
    if (osSettings.cpu_hle_synchronization && !supported)
        LOG_WARNING(Core, "CPU/HLE synchronization unavailable (multicore={}, guest64_backend={}, thread_counter={}); leaving HLE CPU charging disabled", is_multicore, allow_cpu_hle, counter_supported);
    LOG_INFO(Core, "CPU/HLE synchronization: {} (multicore={}, guest64_backend={}, native_cpu_clock={})", CpuHleSynchronizationEnabled(), is_multicore, allow_cpu_hle, native_cpu_clock);
    if (is_multicore) {
        timer_thread = std::make_unique<std::jthread>(ThreadEntry, std::ref(*this));
    }
}

void CoreTiming::ClearPendingEvents() {
    std::scoped_lock lock{advance_lock, basic_lock};
    event_queue.clear();
    NotifyEvent();
}

void CoreTiming::Pause(bool is_paused) {
    if (UsesSharedCpuClock()) shared_clock.Pause(is_paused);
    paused = is_paused;
    pause_event.Set();
#ifdef _WIN32
    if (windows_timer_wait) windows_timer_wait->Notify();
#endif

    if (!is_paused) {
        pause_end_time = GetGlobalTimeNs().count();
    }
}

void CoreTiming::SyncPause(bool is_paused) {
    if (is_paused == paused && paused_set == paused) {
        return;
    }

    Pause(is_paused);
    if (timer_thread) {
        if (!is_paused) {
            pause_event.Set();
        }
        NotifyEvent();
        while (paused_set != is_paused)
            ;
    }

    if (!is_paused) {
        pause_end_time = GetGlobalTimeNs().count();
    }
}

void CoreTiming::SetTime(std::chrono::nanoseconds time) {
    ASSERT(paused);
    std::scoped_lock lock{advance_lock, basic_lock};
    const std::chrono::nanoseconds shift = time - GetGlobalTimeNs();
    if (UsesSharedCpuClock()) {
        shared_clock.SetTime(static_cast<uint64_t>(time.count()));
    } else if (is_multicore) {
        fallback_time_offset_ns.fetch_add(shift.count(), std::memory_order_acq_rel);
        if (UsesNativeCpuClock()) {
            using GuestTicks = std::chrono::duration<int64_t, std::ratio<1, Common::WallClock::CNTFRQ>>;
            const GuestTicks ticks = std::chrono::duration_cast<GuestTicks>(shift);
            native_clock_offset.fetch_add(static_cast<uint64_t>(ticks.count()), std::memory_order_relaxed);
        }
    } else {
        cpu_ticks += static_cast<uint64_t>(shift.count() * 51 / 50); // 1020 MHz
    }
    // The same shift for all the events keeps their order in the heap.
    for (heap_t::iterator itr = event_queue.begin(); itr != event_queue.end(); ++itr) {
        (*itr->handle).time += shift.count();
    }
    // Otherwise a looping event waits until the time comes back to the end of the last pause.
    pause_end_time = time.count();
    for (StorageReadBus& bus : storage_read_buses) {
        bus.Reset();
    }
}

bool CoreTiming::IsRunning() const {
    return !paused_set;
}

bool CoreTiming::HasPendingEvents() const {
    std::scoped_lock lock{basic_lock};
    return !(wait_set && event_queue.empty());
}

void CoreTiming::ScheduleEvent(std::chrono::nanoseconds ns_into_future,
                               const std::shared_ptr<EventType>& event_type, bool absolute_time) {
    {
        std::scoped_lock scope{basic_lock};
        const auto next_time{absolute_time ? ns_into_future : GetGlobalTimeNs() + ns_into_future};

        heap_t::handle_type h{event_queue.emplace(
            Event{next_time.count(), event_fifo_id++, event_type, 0, event_type.get()})};
        (*h).handle = h;
    }

    NotifyEvent();
}

void CoreTiming::RescheduleEvent(std::chrono::nanoseconds ns_into_future,
                                 const std::shared_ptr<EventType>& event_type, bool absolute_time) {
    bool wake;
    {
        std::scoped_lock scope{basic_lock};
        const int64_t next_time{
            (absolute_time ? ns_into_future : GetGlobalTimeNs() + ns_into_future).count()};
        const EventType* const target = event_type.get();
        boost::container::small_vector<heap_t::handle_type, 4> found;
        for (heap_t::iterator itr = event_queue.begin(); itr != event_queue.end(); ++itr) {
            if (itr->type_ptr == target) {
                found.push_back(itr->handle);
            }
        }
        // The timing thread waits for the earliest deadline it saw, which is never later than
        // the current top: an event at or after the top needs no wake up.
        wake = event_queue.empty() || next_time < event_queue.top().time ||
               event_type->precise.load(std::memory_order_relaxed);
        event_type->sequence_number++;
        if (found.empty()) {
            heap_t::handle_type h{event_queue.emplace(Event{next_time, event_fifo_id++, event_type, 0, target})};
            (*h).handle = h;
        } else {
            for (size_t i = 1; i < found.size(); ++i) {
                event_queue.erase(found[i]);
            }
            event_queue.update(found[0],
                               Event{next_time, event_fifo_id++, event_type, 0, target, found[0]});
        }
    }
    if (wake) {
        NotifyEvent();
    }
}

void CoreTiming::ScheduleLoopingEvent(std::chrono::nanoseconds start_time,
                                      std::chrono::nanoseconds resched_time,
                                      const std::shared_ptr<EventType>& event_type,
                                      bool absolute_time) {
    {
        std::scoped_lock scope{basic_lock};
        const auto next_time{absolute_time ? start_time : GetGlobalTimeNs() + start_time};

        heap_t::handle_type h{event_queue.emplace(Event{next_time.count(), event_fifo_id++, event_type,
                                         resched_time.count(), event_type.get()})};
        (*h).handle = h;
    }

    NotifyEvent();
}

void CoreTiming::UnscheduleEvent(const std::shared_ptr<EventType>& event_type,
                                 UnscheduleEventType type) {
    {
        std::scoped_lock lk{basic_lock};

        const EventType* const target = event_type.get();
        boost::container::small_vector<heap_t::handle_type, 4> to_remove;
        for (heap_t::iterator itr = event_queue.begin(); itr != event_queue.end(); ++itr) {
            if (itr->type_ptr == target) {
                to_remove.push_back(itr->handle);
            }
        }

        for (auto& h : to_remove) {
            event_queue.erase(h);
        }

        event_type->sequence_number++;
    }

    // Force any in-progress events to finish
    if (type == UnscheduleEventType::Wait) {
        std::scoped_lock lk{advance_lock};
    }
}

void CoreTiming::AddTicks(uint64_t ticks_to_add) {
    cpu_ticks += ticks_to_add;
    downcount -= static_cast<int64_t>(ticks_to_add);
}

void CoreTiming::Idle() {
    cpu_ticks += 1000U;
}

void CoreTiming::ResetTicks() {
    downcount = MAX_SLICE_LENGTH;
}

void CoreTiming::SetGameTime(std::optional<std::chrono::nanoseconds> time) {
    if (time) {
        game_time_ns.store(time->count(), std::memory_order_release);
        game_time_set.store(true, std::memory_order_release);
    } else if (const int64_t last = game_time_ns.load(std::memory_order_acquire); last != NoGameTime) {
        game_time_offset_ns.store(last - GetGlobalTimeNs().count(), std::memory_order_relaxed);
        game_time_ns.store(NoGameTime, std::memory_order_release);
    }
}

std::chrono::nanoseconds CoreTiming::GetGameTimeNs() const {
    const int64_t time = game_time_ns.load(std::memory_order_acquire);
    if (time != NoGameTime) {
        return std::chrono::nanoseconds{time};
    }
    return GetGlobalTimeNs() + std::chrono::nanoseconds{game_time_offset_ns.load(std::memory_order_relaxed)};
}

std::chrono::nanoseconds CoreTiming::GameTimeOffset() const {
    if (const int64_t time = game_time_ns.load(std::memory_order_acquire); time != NoGameTime) {
        return std::chrono::nanoseconds{time} - GetGlobalTimeNs();
    }
    return std::chrono::nanoseconds{game_time_offset_ns.load(std::memory_order_relaxed)};
}

void CoreTiming::SetGameTimeOffset(std::chrono::nanoseconds offset) {
    game_time_offset_ns.store(offset.count(), std::memory_order_relaxed);
    game_time_ns.store(NoGameTime, std::memory_order_release);
    game_time_set.store(offset.count() != 0, std::memory_order_release);
}

uint64_t CoreTiming::GetClockTicks() const {
    if (game_time_set.load(std::memory_order_acquire)) [[unlikely]]
        return Common::WallClock::NSToCNTPCT(GetGameTimeNs().count());
    if (UsesSharedCpuClock()) return Common::WallClock::NSToCNTPCT(shared_clock.Now());
    if (is_multicore) [[likely]] {
        // The services and the native code of the game compare their ticks.
        if (UsesNativeCpuClock()) return clock->GetCNTPCT() + NativeClockOffset();
        if (fallback_time_offset_ns.load(std::memory_order_acquire))
            return Common::WallClock::NSToCNTPCT(GetGlobalTimeNs().count());
        return clock->GetCNTPCT();
    }
    return Common::WallClock::CPUTickToCNTPCT(cpu_ticks);
}

uint64_t CoreTiming::GetGPUTicks() const {
    if (game_time_set.load(std::memory_order_acquire)) [[unlikely]]
        return Common::WallClock::NSToGPUTick(GetGameTimeNs().count());
    if (UsesSharedCpuClock()) return Common::WallClock::NSToGPUTick(shared_clock.Now());
    if (is_multicore) [[likely]] {
        if (fallback_time_offset_ns.load(std::memory_order_acquire))
            return Common::WallClock::NSToGPUTick(GetGlobalTimeNs().count());
        return clock->GetGPUTick();
    }
    return Common::WallClock::CPUTickToGPUTick(cpu_ticks);
}

std::optional<int64_t> CoreTiming::Advance() {
    std::scoped_lock lock{advance_lock, basic_lock};
    global_timer = GetGlobalTimeNs().count();

    while (!event_queue.empty() && event_queue.top().time <= global_timer) {
        const Event& evt = event_queue.top();

        if (const auto event_type{evt.type.lock()}) {
            const auto evt_time = evt.time;
            const auto evt_sequence_num = event_type->sequence_number;

            if (evt.reschedule_time == 0) {
                event_queue.pop();

                basic_lock.unlock();

                event_type->callback(
                    evt_time, std::chrono::nanoseconds{GetGlobalTimeNs().count() - evt_time});

                basic_lock.lock();
            } else {
                basic_lock.unlock();

                const auto new_schedule_time{event_type->callback(
                    evt_time, std::chrono::nanoseconds{GetGlobalTimeNs().count() - evt_time})};

                basic_lock.lock();

                if (evt_sequence_num != event_type->sequence_number) {
                    // Heap handle is invalidated after external modification.
                    continue;
                }

                const auto next_schedule_time{new_schedule_time.has_value()
                                                  ? new_schedule_time.value().count()
                                                  : evt.reschedule_time};

                // If this event was scheduled into a pause, its time now is going to be way
                // behind. Re-set this event to continue from the end of the pause.
                auto next_time{evt.time + next_schedule_time};
                if (evt.time < pause_end_time) {
                    next_time = pause_end_time + next_schedule_time;
                }

                event_queue.update(evt.handle, Event{next_time, event_fifo_id++, evt.type,
                                                     next_schedule_time, evt.type_ptr,
                                                     evt.handle});
            }
        } else {
            // Its owner is gone: left at the top of the queue, this loop would never end.
            event_queue.pop();
        }

        global_timer = GetGlobalTimeNs().count();
    }

#ifdef _WIN32
    next_precise_time.reset();
    for (const Event& evt : event_queue) {
        const std::shared_ptr<EventType> event_type{evt.type.lock()};
        if (event_type && event_type->precise.load(std::memory_order_relaxed) &&
            (!next_precise_time || evt.time < *next_precise_time)) {
            next_precise_time = evt.time;
        }
    }
#endif

    if (!event_queue.empty()) {
        return event_queue.top().time;
    } else {
        return std::nullopt;
    }
}

void CoreTiming::ThreadLoop() {
    has_started = true;
    while (!shutting_down) {
        while (!paused) {
            paused_set = false;
            const auto next_time = Advance();
            if (next_time) {
                // There are more events left in the queue, wait until the next event.
                int64_t wait_time = WaitTimeNs(*next_time);
                if (wait_time > 0) {
#ifdef _WIN32
                    while (!paused && !event.IsSet() && wait_time > 0) {
                        wait_time = WaitTimeNs(*next_time);
                        if (wait_time <= 0) break;
                        const bool use_shared_clock = UsesSharedCpuClock();
                        if (use_shared_clock && shared_clock.CompilationBlocks(*next_time)) {
                            // Serialize the snapshot with compilation-end notification
                            // so resuming a frozen CPU cannot miss this wakeup.
                            bool blocked{};
                            {
                                std::scoped_lock lock{compilation_wait_guard};
                                blocked = UsesSharedCpuClock() && shared_clock.CompilationBlocks(*next_time);
                                compilation_wait_deadline = *next_time;
                                waiting_for_compilation = blocked;
                            }
                            if (blocked) {
                                const bool ok = windows_timer_wait ? windows_timer_wait->WaitForNotification()
                                                                   : (event.Wait(), true);
                                {
                                    std::scoped_lock lock{compilation_wait_guard};
                                    waiting_for_compilation = false;
                                }
                                if (!ok) {
                                    DisableCpuHleSynchronization("high-resolution timer wait failed");
                                }
                                continue;
                            }
                        }
                        if (windows_timer_wait) {
                            const int64_t max_margin = MaxTimerWaitMarginNs();
                            if (timer_wait_margin_ns > max_margin) {
                                timer_wait_margin_ns = max_margin;
                            }
                            // Before a precise event, stop as early as the timer has recently fired
                            // late, and finish below that here. Before the others, and on CPUs
                            // without WAITPKG/MONITORX, the margin is small so that HostTiming
                            // sleeps instead of keeping a core busy.
                            const std::optional<int64_t> precise_wait =
                                next_precise_time ? std::optional{WaitTimeNs(*next_precise_time)} : std::nullopt;
                            const int64_t sleep_time =
                                TimerSleepNs(wait_time, std::min(max_margin, max_busy_spin_margin_ns),
                                             precise_wait, timer_wait_margin_ns);
                            if (sleep_time > 0) {
                                int64_t late_ns;
                                const bool ok = windows_timer_wait->Wait(sleep_time, late_ns);
                                if (!ok) {
                                    if (use_shared_clock) {
                                        DisableCpuHleSynchronization("high-resolution timer wait failed");
                                    } else {
                                        Common::Windows::SleepForOneTick();
                                    }
                                } else if (late_ns >= 0) {
                                    const int64_t min_margin = std::min(min_timer_wait_margin_ns, max_margin);
                                    const int64_t late = std::max(min_margin, std::min(late_ns, max_margin));
                                    timer_wait_margin_ns =
                                        late > timer_wait_margin_ns
                                            ? late
                                            : timer_wait_margin_ns - (timer_wait_margin_ns - late) / 256;
                                }
                            } else {
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64)
                                Common::X64::MicroSleep();
#else
                                std::this_thread::yield();
#endif
                            }
                        } else if (wait_time >= timer_resolution_ns.load(std::memory_order_relaxed)) {
                            Common::Windows::SleepForOneTick();
                        } else {
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64)
                            Common::X64::MicroSleep();
#else
                            std::this_thread::yield();
#endif
                        }
                    }

                    if (event.IsSet()) {
                        event.Reset();
                    }
#else
                    // Use the same frozen-clock predicate and wake handshake as
                    // Windows. A deadline cannot expire while a participant is
                    // compiling; wait for a transition instead of polling it.
                    bool blocked = false;
                    if (UsesSharedCpuClock() && shared_clock.CompilationBlocks(*next_time)) {
                        std::scoped_lock lock{compilation_wait_guard};
                        blocked = UsesSharedCpuClock() && shared_clock.CompilationBlocks(*next_time);
                        compilation_wait_deadline = *next_time;
                        waiting_for_compilation = blocked;
                    }
                    if (blocked) event.Wait();
                    else event.WaitFor(std::chrono::nanoseconds(wait_time));
                    if (blocked) {
                        std::scoped_lock lock{compilation_wait_guard};
                        waiting_for_compilation = false;
                    }
#endif
                }
            } else {
                // Queue is empty, wait until another event is scheduled and signals us to
                // continue.
                wait_set = true;
                event.Wait();
            }
            wait_set = false;
        }

        paused_set = true;
        pause_event.Wait();
    }
}

void CoreTiming::Reset() {
    paused = true;
    shutting_down = true;
    pause_event.Set();
    NotifyEvent();
    if (timer_thread) {
        timer_thread->join();
    }
    timer_thread.reset();
#ifdef _WIN32
    windows_timer_wait.reset();
#endif
    has_started = false;
}

int64_t CoreTiming::WaitTimeNs(int64_t deadline) const {
    if (UsesSharedCpuClock())
        return shared_clock.HostWaitNs(static_cast<uint64_t>(deadline));
    return deadline - GetGlobalTimeNs().count();
}

std::chrono::nanoseconds CoreTiming::GetGlobalTimeNs() const {
    if (UsesSharedCpuClock()) return std::chrono::nanoseconds{shared_clock.Now()};
    if (is_multicore) [[likely]] {
        const auto offset = fallback_time_offset_ns.load(std::memory_order_acquire);
        return clock->GetTimeNS() + std::chrono::nanoseconds{offset};
    }
    return std::chrono::nanoseconds{Common::WallClock::CPUTickToNS(cpu_ticks)};
}

std::chrono::microseconds CoreTiming::GetGlobalTimeUs() const {
    if (UsesSharedCpuClock()) return std::chrono::duration_cast<std::chrono::microseconds>(GetGlobalTimeNs());
    if (is_multicore) [[likely]] {
        if (fallback_time_offset_ns.load(std::memory_order_acquire))
            return std::chrono::duration_cast<std::chrono::microseconds>(GetGlobalTimeNs());
        return clock->GetTimeUS();
    }
    return std::chrono::microseconds{Common::WallClock::CPUTickToUS(cpu_ticks)};
}

#ifdef _WIN32
int64_t CoreTiming::MaxTimerWaitMarginNs() const {
    const int64_t res_ns = timer_resolution_ns.load(std::memory_order_relaxed);
    if (HasLowPowerMicroSleep()) {
        return res_ns;
    }
    return std::min(res_ns, max_busy_spin_margin_ns);
}

void CoreTiming::SetTimerResolutionNs(std::chrono::nanoseconds ns) {
    timer_resolution_ns.store(ns.count(), std::memory_order_relaxed);
    if (!has_started) {
        timer_wait_margin_ns = MaxTimerWaitMarginNs();
    }
}
#endif

bool CoreTiming::CpuHleSynchronizationEnabled() const {
    return cpu_hle_enabled.load(std::memory_order_acquire);
}

bool CoreTiming::UsesSharedCpuClock() const {
    return shared_cpu_clock_enabled.load(std::memory_order_acquire);
}

void CoreTiming::DisableCpuHleSynchronization(const char* reason) {
    std::scoped_lock lock{cpu_hle_transition_guard};
    if (!CpuHleSynchronizationEnabled() && !UsesSharedCpuClock()) return;
    // NCE already uses the native time domain; fallback must not offset its
    // ticks away from the counter read directly by guest instructions.
    if (UsesSharedCpuClock()) {
        shared_clock.Pause(true);
        const int64_t now = static_cast<int64_t>(shared_clock.Now());
        fallback_time_offset_ns.store(now - clock->GetTimeNS().count(), std::memory_order_release);
        shared_cpu_clock_enabled.store(false, std::memory_order_release);
    }
    cpu_hle_enabled.store(false, std::memory_order_release);
    cpu_hle_failed.store(true, std::memory_order_release);
    NotifyEvent();
    LOG_ERROR(Core, "CPU/HLE synchronization disabled: {}; normal timing resumed for this session", reason);
}

void CoreTiming::NotifyEvent() {
    event.Set();
#ifdef _WIN32
    if (windows_timer_wait) windows_timer_wait->Notify();
#endif
}

void CoreTiming::CpuCompilation(uint32_t core, bool compiling) {
    if (!UsesSharedCpuClock()) return;
    shared_clock.Compile(core, compiling);
    if (!compiling) {
        std::scoped_lock lock{compilation_wait_guard};
        // A different CPU may still freeze this deadline. Wake only when the
        // wait can make progress, and consume its notification before releasing
        // the guard so subsequent blocks cannot repeatedly signal the same wait.
        if (waiting_for_compilation &&
            !shared_clock.CompilationBlocks(compilation_wait_deadline)) {
            waiting_for_compilation = false;
            NotifyEvent();
        }
    }
}

void CoreTiming::SetCpuRunnableMask(uint32_t mask) {
    if (UsesSharedCpuClock()) shared_clock.SetRunnableMask(mask);
}

void CoreTiming::BeginCpuRun(uint32_t core) {
    if (UsesSharedCpuClock()) shared_clock.Begin(core);
}

void CoreTiming::EndCpuRun(uint32_t core) {
    if (UsesSharedCpuClock()) shared_clock.End(core);
}

} // namespace Core::Timing
