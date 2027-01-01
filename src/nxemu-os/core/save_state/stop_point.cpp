// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/stop_point.h"

#include <algorithm>

#include "core/hle/kernel/k_interrupt_manager.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_scheduler_lock_and_sleep.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "module_common/log.h"

namespace SaveState
{

bool StopPoint::Hold(Kernel::KThread & thread)
{
    CpuThreadContext context{};
    m_process.GetCpuCore(static_cast<int32_t>(m_kernel.CurrentPhysicalCoreIndex()))->GetContext(context);
    if (m_process.IsInNativePatch(context.pc))
    {
        m_has_to_retry.store(true, std::memory_order_release);
        return false;
    }
    Kernel::KScopedSchedulerLock lock{m_kernel};
    if (IsClosed() && !thread.IsTerminationRequested())
    {
        thread.RequestSuspend(Kernel::SuspendType::SaveState);
    }
    return true;
}

void StopPoint::Close()
{
    Kernel::KScopedSchedulerLock lock{m_kernel};
    m_closed.store(true, std::memory_order_release);
    Kernel::KInterruptManager::SendInterProcessorInterrupt(m_kernel, m_process.GetPhysicalCoreMask());
}

void StopPoint::Open()
{
    Kernel::KScopedLightLock list_lock{m_process.GetListLock()};
    Kernel::KScopedSchedulerLock lock{m_kernel};
    m_closed.store(false, std::memory_order_release);
    for (Kernel::KThread & thread : m_process.GetThreadList())
    {
        if (thread.IsSuspendRequested(Kernel::SuspendType::SaveState))
        {
            thread.Resume(Kernel::SuspendType::SaveState);
        }
    }
}

bool StopPoint::AllHeld()
{
    Kernel::KScopedLightLock list_lock{m_process.GetListLock()};
    Kernel::KScopedSchedulerLock lock{m_kernel};
    if (m_has_to_retry.exchange(false, std::memory_order_acq_rel))
    {
        Kernel::KInterruptManager::SendInterProcessorInterrupt(m_kernel, m_process.GetPhysicalCoreMask());
    }
    return std::all_of(m_process.GetThreadList().begin(), m_process.GetThreadList().end(), [](Kernel::KThread & thread) { return thread.IsAtSaveStatePoint(); });
}

void StopPoint::LogRunning()
{
    Kernel::KScopedLightLock list_lock{m_process.GetListLock()};
    Kernel::KScopedSchedulerLock lock{m_kernel};
    for (Kernel::KThread & thread : m_process.GetThreadList())
    {
        if (!thread.IsAtSaveStatePoint())
        {
            LOG_WARNING(Kernel, "Thread {} is not at rest: state {}, suspended {}, system call {} ({:#x}), wait reason {}, core {}", thread.GetThreadId(), static_cast<int>(thread.GetState()), thread.IsSuspended(), thread.IsCallingSvc(), thread.GetSvcId(), static_cast<int>(thread.GetWaitReasonForDebugging()), thread.GetActiveCore());
        }
    }
}

} // namespace SaveState
