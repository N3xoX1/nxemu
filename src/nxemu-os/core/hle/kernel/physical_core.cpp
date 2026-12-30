// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(_M_X64) || defined(__x86_64__) || defined(ARCHITECTURE_x86_64)
#include <chrono>
#include <immintrin.h>
#endif
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/debugger/debugger.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/kernel/svc.h"
#include "module_common/log.h"

namespace Kernel {

namespace
{
bool HasHaltReason(CpuHaltReason reasons, CpuHaltReason reason)
{
    return (static_cast<uint32_t>(reasons) & static_cast<uint32_t>(reason)) != 0;
}
} // namespace

PhysicalCore::PhysicalCore(KernelCore & kernel, uint32_t core_index) :
    m_kernel{kernel}, 
    m_core_index{core_index}
{
    m_is_single_core = !kernel.IsMulticore();
}
PhysicalCore::~PhysicalCore() = default;

void PhysicalCore::RunThread(Kernel::KThread * thread)
{
    auto * process = thread->GetOwnerKProcess();
    auto & system = m_kernel.System();
    auto * interface = process->GetCpuCore(m_core_index);

    interface->Initialize();

    const auto EnterContext = [&]() {
        // Lock the core context.
        std::scoped_lock lk{m_guard};

        // Check if we are already interrupted. If we are, we can just stop immediately.
        if (IsInterrupted())
        {
            return false;
        }

        // Mark that we are running.
        m_cpucore = interface;
        m_current_thread = thread;

        // Acquire the lock on the thread parameters.
        // This allows us to force synchronization with Interrupt.
        interface->LockThread(thread);

        return true;
    };

    const auto ExitContext = [&]() {
        // Unlock the thread.
        interface->UnlockThread(thread);

        // Lock the core context.
        std::scoped_lock lk{m_guard};

        // On exit, we no longer are running.
        m_cpucore = nullptr;
        m_current_thread = nullptr;
    };

    while (true)
    {
        // If the thread is scheduled for termination, exit.
        if (thread->HasDpc() && thread->IsTerminationRequested())
        {
            thread->Exit();
        }

        // Notify the debugger and go to sleep if a step was performed
        // and this thread has been scheduled again.
        if (thread->GetStepState() == StepState::StepPerformed)
        {
            if (system.DebuggerEnabled())
            {
                UNIMPLEMENTED();
            }
            thread->RequestSuspend(SuspendType::Debug);
            return;
        }

        // Otherwise, run the thread.
        CpuHaltReason hr{};
        {
            // If we were interrupted, exit immediately.
            if (!EnterContext())
            {
                return;
            }
#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
            const bool trace_run = thread->diagnostic_svc_id.load(std::memory_order_relaxed) != 0xb ||
                static_cast<int64_t>(thread->diagnostic_svc_arg0.load(std::memory_order_relaxed)) > 0;
            KThread::DiagnosticEvent run_event;
            if (trace_run)
            {
                run_event.time_ns = KThread::DiagnosticNowNs();
                CpuThreadContext before{};
                interface->GetContext(before);
                run_event.values[0] = before.pc;
            }
#endif

            if (thread->GetStepState() == StepState::StepPending)
            {
                hr = interface->StepThread(thread);

                if (HasHaltReason(hr, CpuHaltReason::StepThread))
                {
                    thread->SetStepState(StepState::StepPerformed);
                }
            }
            else
            {
                hr = interface->RunThread(thread);
            }

#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
            if (trace_run)
            {
                CpuThreadContext after{};
                interface->GetContext(after);
                run_event.kind = 0;
                run_event.values[1] = KThread::DiagnosticNowNs();
                run_event.values[2] = after.pc;
                run_event.values[3] = after.lr;
                run_event.values[4] = static_cast<uint64_t>(hr);
                run_event.values[5] = m_core_index;
                interface->GetRunDiagnostics(run_event.jit);
                run_event.values[6] = run_event.jit.guest_ticks;
                run_event.values[7] = run_event.jit.guest_ticks_counted;
                thread->RecordDiagnosticEvent(run_event);
            }
#endif
            ExitContext();
        }

        // Determine why we stopped.
        const bool supervisor_call = HasHaltReason(hr, CpuHaltReason::SupervisorCall);
        const bool prefetch_abort = HasHaltReason(hr, CpuHaltReason::PrefetchAbort);
        const bool breakpoint = HasHaltReason(hr, CpuHaltReason::InstructionBreakpoint);
        const bool data_abort = HasHaltReason(hr, CpuHaltReason::DataAbort);
        const bool interrupt = HasHaltReason(hr, CpuHaltReason::BreakLoop);

        // Since scheduling may occur here, we cannot use any cached
        // state after returning from calls we make.

        // Notify the debugger and go to sleep if a breakpoint was hit,
        // or if the thread is unable to continue for any reason.
        if (breakpoint || prefetch_abort)
        {
            if (breakpoint)
            {
                interface->RewindBreakpointInstruction();
            }
            if (system.DebuggerEnabled())
            {
                UNIMPLEMENTED();
            }
            else
            {
                CpuThreadContext ctx{};
                interface->GetContext(ctx);
                LOG_CRITICAL(Core_ARM, "Guest {} at pc={:#018x}, suspending thread",
                             prefetch_abort ? "prefetch abort" : "breakpoint", ctx.pc);
                LogBacktrace();
            }
            thread->RequestSuspend(SuspendType::Debug);
            return;
        }

        // Notify the debugger and go to sleep on data abort.
        if (data_abort)
        {
            if (system.DebuggerEnabled())
            {
                UNIMPLEMENTED();
            }
            thread->RequestSuspend(SuspendType::Debug);
            return;
        }

        // Handle system calls.
        if (supervisor_call)
        {
            // Perform call.
            Svc::Call(system, interface->GetSvcNumber());
            return;
        }

        // Handle external interrupt sources.
        if (interrupt || m_is_single_core)
        {
            return;
        }
    }
}

void PhysicalCore::LoadContext(const KThread * thread)
{
    auto * const process = thread->GetOwnerKProcess();
    if (!process)
    {
        // Kernel threads do not run on emulated CPU cores.
        return;
    }

    auto * interface = process->GetCpuCore(m_core_index);
    if (interface)
    {
        interface->SetContext(thread->GetContext());
        interface->SetTpidrroEl0(thread->GetTlsAddress().GetValue());
        interface->SetWatchpointArray(process->GetWatchpoints().data(), (uint32_t)process->GetWatchpoints().size());
    }
}

void PhysicalCore::LoadSvcArguments(const KProcess & process, const uint64_t (&args)[8])
{
    process.GetCpuCore(m_core_index)->SetSvcArguments(args);
}

void PhysicalCore::SaveContext(KThread * thread) const
{
    auto * const process = thread->GetOwnerKProcess();
    if (!process)
    {
        // Kernel threads do not run on emulated CPU cores.
        return;
    }

    auto * interface = process->GetCpuCore(m_core_index);
    if (interface)
    {
        interface->GetContext(thread->GetContext());
    }
}

void PhysicalCore::SaveSvcArguments(KProcess & process, uint64_t (&args)[8]) const
{
    process.GetCpuCore(m_core_index)->GetSvcArguments(args);
}

void PhysicalCore::CloneFpuStatus(KThread * dst) const
{
    auto * process = dst->GetOwnerKProcess();

    CpuThreadContext ctx{};
    process->GetCpuCore(m_core_index)->GetContext(ctx);

    dst->GetContext().fpcr = ctx.fpcr;
    dst->GetContext().fpsr = ctx.fpsr;
}

void PhysicalCore::LogBacktrace()
{
    auto * process = GetCurrentProcessPointer(m_kernel);
    if (!process)
    {
        return;
    }

    auto * interface = process->GetCpuCore(m_core_index);
    if (interface)
    {
        process->LogBacktrace(*interface);
    }
}

void PhysicalCore::Idle()
{
#if defined(_M_X64) || defined(__x86_64__) || defined(ARCHITECTURE_x86_64)
    // Waking a sleeping host thread costs tens of microseconds, and guest threads wake each other often
    const std::chrono::steady_clock::time_point spin_end = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
    while (!IsInterrupted() && std::chrono::steady_clock::now() < spin_end)
    {
        _mm_pause();
    }
#endif
    InterruptStateType expected = InterruptClear;
    if (m_interrupt_state.compare_exchange_strong(expected, InterruptWaiting, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        m_interrupt_state.wait(InterruptWaiting, std::memory_order_acquire);
    }
}

bool PhysicalCore::IsInterrupted() const
{
    return m_interrupt_state.load(std::memory_order_acquire) == InterruptPending;
}

void PhysicalCore::Interrupt()
{
    // Lock core context.
    std::scoped_lock lk{m_guard};

    // Load members.
    auto * cpucore = m_cpucore;
    auto * thread = m_current_thread;

    // Add interrupt flag and only wake the core if it is parked in Idle().
    if (m_interrupt_state.exchange(InterruptPending, std::memory_order_acq_rel) == InterruptWaiting)
    {
        m_interrupt_state.notify_one();
    }

    // If there is no thread running, we are done.
    if (cpucore == nullptr)
    {
        return;
    }

    // Interrupt the CPU.
    cpucore->SignalInterrupt(thread);
}

void PhysicalCore::ClearInterrupt()
{
    std::scoped_lock lk{m_guard};
    m_interrupt_state.store(InterruptClear, std::memory_order_release);
}

} // namespace Kernel
