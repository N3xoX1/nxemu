// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_scheduler.h"

namespace Kernel {

void KHardwareTimer::Initialize() {
    // Create the timing callback to register with CoreTiming.
    m_event_type = Core::Timing::CreateEvent("KHardwareTimer::Callback",
                                             [this](int64_t, std::chrono::nanoseconds) {
                                                 this->DoTask();
                                                 return std::nullopt;
                                             });
}

void KHardwareTimer::Finalize() {
    m_kernel.System().CoreTiming().UnscheduleEvent(m_event_type);
    m_wakeup_time = std::numeric_limits<int64_t>::max();
    m_event_type.reset();
}

void KHardwareTimer::DoTask() {
    // Handle the interrupt.
    {
        KScopedSchedulerLock slk{m_kernel};
        KScopedSpinLock lk(this->GetLock());

        //! Ignore this event if needed.
        if (!this->GetInterruptEnabled()) {
            return;
        }

        // Disable the timer interrupt while we handle this.
        // Not necessary due to core timing already having popped this event to call it.
        // this->DisableInterrupt();
        m_wakeup_time = std::numeric_limits<int64_t>::max();

        if (const int64_t next_time = this->DoInterruptTaskImpl(GetTick());
            0 < next_time && next_time <= m_wakeup_time) {
            // We have a next time, so we should set the time to interrupt and turn the interrupt
            // on.
            this->EnableInterrupt(next_time);
        }
    }

    // Clear the timer interrupt.
    // Kernel::GetInterruptManager().ClearInterrupt(KInterruptName_NonSecurePhysicalTimer,
    //                                              GetCurrentCoreId());
}

void KHardwareTimer::ShiftTime(int64_t shift) {
    KScopedSchedulerLock slk{m_kernel};
    KScopedSpinLock lk(this->GetLock());
    this->ShiftTasks(shift);
    if (this->GetInterruptEnabled()) {
        m_wakeup_time += shift;
    }
}

void KHardwareTimer::EnableInterrupt(int64_t wakeup_time) {
    // Move the queued event, if any, instead of removing it and queueing a new one: one lock,
    // and the timing thread is woken only when this becomes its earliest deadline.
    m_wakeup_time = wakeup_time;
    m_kernel.System().CoreTiming().RescheduleEvent(std::chrono::nanoseconds{m_wakeup_time},
                                                   m_event_type, true);
}

void KHardwareTimer::DisableInterrupt() {
    // No event is queued while the interrupt is off: DoTask turns it off after its event left
    // the queue.
    if (!this->GetInterruptEnabled()) {
        return;
    }
    m_kernel.System().CoreTiming().UnscheduleEvent(m_event_type,
                                                   Core::Timing::UnscheduleEventType::NoWait);
    m_wakeup_time = std::numeric_limits<int64_t>::max();
}

int64_t KHardwareTimer::GetTick() const {
    return m_kernel.System().CoreTiming().GetGlobalTimeNs().count();
}

bool KHardwareTimer::GetInterruptEnabled() {
    return m_wakeup_time != std::numeric_limits<int64_t>::max();
}

} // namespace Kernel
