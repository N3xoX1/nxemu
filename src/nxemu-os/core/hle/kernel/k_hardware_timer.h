// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <limits>

#include "core/hle/kernel/k_hardware_timer_base.h"
#include "core/wall_clock.h"

namespace Core::Timing {
struct EventType;
} // namespace Core::Timing

namespace Kernel {

class KHardwareTimer : /* public KInterruptTask, */ public KHardwareTimerBase {
public:
    // SVC timeouts include two guest timer ticks. Our deadlines remain in
    // nanoseconds, so round this margin up rather than adding two nanoseconds.
    static constexpr int64_t DefaultTimeIncrementNanoseconds =
        (2 * 1'000'000'000LL + Common::WallClock::CNTFRQ - 1) / Common::WallClock::CNTFRQ;
    static_assert(DefaultTimeIncrementNanoseconds == 105);

    explicit KHardwareTimer(KernelCore& kernel) : KHardwareTimerBase{kernel} {}

    // Public API.
    void Initialize();
    void Finalize();

    int64_t GetTick() const;

    int64_t GetTimeoutDeadlineNs(int64_t timeout_ns) const {
        // Preserve immediate polling and infinite waits without reading the clock.
        if (timeout_ns <= 0) {
            return timeout_ns;
        }
        if (const int64_t deadline = GetCurrentThread(m_kernel).TakeResumedDeadline()) {
            return deadline;
        }

        constexpr int64_t max_deadline = (std::numeric_limits<int64_t>::max)();
        if (timeout_ns > max_deadline - DefaultTimeIncrementNanoseconds) {
            return max_deadline;
        }

        const int64_t offset_ns = timeout_ns + DefaultTimeIncrementNanoseconds;
        const int64_t now_ns = GetTick();
        // The timer is nonnegative. Check the remaining range before adding;
        // a check after signed overflow would already be undefined behavior.
        if (static_cast<uint64_t>(now_ns) > static_cast<uint64_t>(max_deadline - offset_ns)) {
            return max_deadline;
        }
        return now_ns + offset_ns;
    }

    void RegisterAbsoluteTask(KTimerTask* task, int64_t task_time) {
        KScopedDisableDispatch dd{m_kernel};
        KScopedSpinLock lk{this->GetLock()};

        if (this->RegisterAbsoluteTaskImpl(task, task_time)) {
            if (task_time <= m_wakeup_time) {
                this->EnableInterrupt(task_time);
            }
        }
    }

    /// Moves the deadlines when the time of the kernel is moved.
    void ShiftTime(int64_t shift);

private:
    void EnableInterrupt(int64_t wakeup_time);
    void DisableInterrupt();
    bool GetInterruptEnabled();
    void DoTask();

private:
    // Absolute time in nanoseconds
    int64_t m_wakeup_time{std::numeric_limits<int64_t>::max()};
    std::shared_ptr<Core::Timing::EventType> m_event_type{};
};

} // namespace Kernel
