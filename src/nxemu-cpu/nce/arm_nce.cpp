// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdint.h>

#include <nxemu-module-spec/cpu.h>
#include "nce/arm_nce.h"
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include "nce/interpreter_visitor.h"
#include "nce/patcher.h"
#include "common/literals.h"
#include <cstdint>
#include "nce/signal_chain.h"
#include "common/asserts.h"

#include <signal.h>
#if !defined(__APPLE__)
#include <asm/sigcontext.h>
#include <sys/syscall.h>
#endif
#if defined(__ANDROID__)
#include "nce/host_pointer_auth.h"
#endif
#include <unistd.h>

namespace Core
{

// The Darwin entry, exits and fault handling are in arm_nce_darwin.cpp.
#if !defined(__APPLE__)
namespace
{

struct sigaction g_orig_bus_action;
struct sigaction g_orig_segv_action;
struct sigaction g_orig_return_to_run_code_action;
struct sigaction g_orig_break_from_run_code_action;
struct sigaction g_orig_alignment_fault_action;
struct sigaction g_orig_illegal_instruction_action;
struct sigaction g_orig_breakpoint_action;

// The handlers below live in the CPU module. Restore the previous ones when the
// module is unloaded, so a later signal does not jump into unmapped code.
struct SignalHandlerRestorer
{
    bool installed = false;

    ~SignalHandlerRestorer()
    {
        if (!installed)
        {
            return;
        }
        Common::SigAction(ReturnToRunCodeByExceptionLevelChangeSignal, &g_orig_return_to_run_code_action, nullptr);
        Common::SigAction(BreakFromRunCodeSignal, &g_orig_break_from_run_code_action, nullptr);
        Common::SigAction(GuestAlignmentFaultSignal, &g_orig_alignment_fault_action, nullptr);
        Common::SigAction(GuestAccessFaultSignal, &g_orig_segv_action, nullptr);
        Common::SigAction(GuestIllegalInstructionSignal, &g_orig_illegal_instruction_action, nullptr);
        Common::SigAction(GuestBreakpointSignal, &g_orig_breakpoint_action, nullptr);
    }
} g_signal_handler_restorer;

// Verify assembly offsets.
static_assert(offsetof(NativeExecutionParameters, native_context) == TpidrEl0NativeContext);
static_assert(offsetof(NativeExecutionParameters, lock) == TpidrEl0Lock);
static_assert(offsetof(NativeExecutionParameters, magic) == TpidrEl0TlsMagic);
static_assert(NativeExecutionParameters{}.magic == TlsMagic);

fpsimd_context * GetFloatingPointState(mcontext_t & host_ctx)
{
    _aarch64_ctx * header = reinterpret_cast<_aarch64_ctx *>(&host_ctx.__reserved);
    while (header->magic != FPSIMD_MAGIC)
    {
        header = reinterpret_cast<_aarch64_ctx *>(reinterpret_cast<char *>(header) + header->size);
    }
    return reinterpret_cast<fpsimd_context *>(header);
}

// The syndrome of a data abort tells whether the access was a read
bool IsReadFault(const mcontext_t & host_ctx)
{
    constexpr uint32_t data_abort = 0x24;
    constexpr uint64_t write_not_read = 1ULL << 6;
    const uint8_t * record = reinterpret_cast<const uint8_t *>(&host_ctx.__reserved);
    const uint8_t * const end = record + sizeof(host_ctx.__reserved);
    while (record + sizeof(esr_context) <= end)
    {
        const _aarch64_ctx * const header = reinterpret_cast<const _aarch64_ctx *>(record);
        if (header->magic == ESR_MAGIC)
        {
            const uint64_t esr = reinterpret_cast<const esr_context *>(record)->esr;
            return ((esr >> 26) & 0x3F) == data_abort && (esr & write_not_read) == 0;
        }
        if (header->magic == 0 || header->size == 0)
        {
            break;
        }
        record += header->size;
    }
    return false;
}

using namespace Common::Literals;
constexpr uint32_t StackSize = 128_KiB;
constexpr uint64_t NcePageSize = 0x1000;
constexpr uint64_t NcePageMask = NcePageSize - 1;

} // namespace

void * ArmNce::RestoreGuestContext(void * raw_context)
{
    mcontext_t & host_ctx = static_cast<ucontext_t *>(raw_context)->uc_mcontext;

    NativeExecutionParameters * tpidr = reinterpret_cast<NativeExecutionParameters *>(host_ctx.regs[9]);
    GuestContext * guest_ctx = static_cast<GuestContext *>(tpidr->native_context);

    fpsimd_context * fpctx = GetFloatingPointState(host_ctx);

    std::memcpy(guest_ctx->host_ctx.host_saved_vregs.data(), &fpctx->vregs[8], sizeof(guest_ctx->host_ctx.host_saved_vregs));
    std::memcpy(guest_ctx->host_ctx.host_saved_regs.data(), &host_ctx.regs[19], sizeof(guest_ctx->host_ctx.host_saved_regs));

    guest_ctx->host_ctx.host_sp = host_ctx.sp;
    guest_ctx->host_ctx.host_fpcr = fpctx->fpcr;
    guest_ctx->host_ctx.host_fpsr = fpctx->fpsr;

    host_ctx.sp = guest_ctx->sp;
    host_ctx.pc = guest_ctx->pc;
    host_ctx.pstate = guest_ctx->pstate;
    fpctx->fpcr = guest_ctx->fpcr;
    fpctx->fpsr = guest_ctx->fpsr;
    std::memcpy(host_ctx.regs, guest_ctx->cpu_registers.data(), sizeof(host_ctx.regs));
    std::memcpy(fpctx->vregs, guest_ctx->vector_registers.data(), sizeof(fpctx->vregs));
    return tpidr;
}

void ArmNce::SaveGuestContext(GuestContext * guest_ctx, void * raw_context)
{
    mcontext_t & host_ctx = static_cast<ucontext_t *>(raw_context)->uc_mcontext;
    fpsimd_context * fpctx = GetFloatingPointState(host_ctx);

    std::memcpy(guest_ctx->cpu_registers.data(), host_ctx.regs, sizeof(host_ctx.regs));
    std::memcpy(guest_ctx->vector_registers.data(), fpctx->vregs, sizeof(fpctx->vregs));
    guest_ctx->fpsr = fpctx->fpsr;
    guest_ctx->fpcr = fpctx->fpcr;
    guest_ctx->pstate = static_cast<uint32_t>(host_ctx.pstate);
    guest_ctx->pc = host_ctx.pc;
    guest_ctx->sp = host_ctx.sp;

    host_ctx.sp = guest_ctx->host_ctx.host_sp;
    fpctx->fpcr = guest_ctx->host_ctx.host_fpcr;
    fpctx->fpsr = guest_ctx->host_ctx.host_fpsr;

    std::memcpy(&host_ctx.regs[19], guest_ctx->host_ctx.host_saved_regs.data(), sizeof(guest_ctx->host_ctx.host_saved_regs));
    std::memcpy(&fpctx->vregs[8], guest_ctx->host_ctx.host_saved_vregs.data(), sizeof(guest_ctx->host_ctx.host_saved_vregs));

    host_ctx.pc = guest_ctx->host_ctx.host_saved_regs[11];
    host_ctx.regs[0] = guest_ctx->esr_el1.exchange(0);
}

bool ArmNce::HandleFailedGuestFault(GuestContext * guest_ctx, void * raw_info, void * raw_context)
{
    mcontext_t & host_ctx = static_cast<ucontext_t *>(raw_context)->uc_mcontext;
    siginfo_t * info = static_cast<siginfo_t *>(raw_info);

    const bool is_prefetch_abort = host_ctx.pc == reinterpret_cast<uint64_t>(info->si_addr);

    if (!is_prefetch_abort)
    {
        host_ctx.pc += 4;
        return true;
    }

    guest_ctx->esr_el1.fetch_or((uint64_t)CpuHaltReason::PrefetchAbort);

    NativeExecutionParameters & thread_params = guest_ctx->parent->m_running_thread->GetNativeExecutionParameters();
    thread_params.lock = SpinLockLocked;

    SaveGuestContext(guest_ctx, raw_context);
    return false;
}

bool ArmNce::HandleGuestAlignmentFault(GuestContext * guest_ctx, void * raw_info, void * raw_context)
{
    mcontext_t & host_ctx = static_cast<ucontext_t *>(raw_context)->uc_mcontext;
    fpsimd_context * fpctx = GetFloatingPointState(host_ctx);
    std::optional<uint64_t> next_pc = MatchAndExecuteOneInstruction(*guest_ctx->memory, &host_ctx, fpctx);
    if (next_pc)
    {
        host_ctx.pc = *next_pc;
        return true;
    }
    return HandleFailedGuestFault(guest_ctx, raw_info, raw_context);
}

bool ArmNce::HandleGuestAccessFault(GuestContext * guest_ctx, void * raw_info, void * raw_context)
{
    siginfo_t * info = static_cast<siginfo_t *>(raw_info);

    const uint64_t addr = (reinterpret_cast<uint64_t>(info->si_addr) & ~NcePageMask);
    // The GPU data of the page is written to guest memory before the guest reads it
    if (IsReadFault(static_cast<ucontext_t *>(raw_context)->uc_mcontext) && guest_ctx->memory->NceTrackReads(addr))
    {
        return true;
    }
    if (guest_ctx->memory->InvalidateNCE(addr, NcePageSize))
    {
        // We handled the access successfully and are returning to guest code.
        return true;
    }

    return HandleFailedGuestFault(guest_ctx, raw_info, raw_context);
}

bool ArmNce::HandleGuestIllegalInstruction(GuestContext * guest_ctx, void * raw_info, void * raw_context)
{
    // The fault address is the instruction itself: this halts the guest thread as a prefetch abort.
    return HandleFailedGuestFault(guest_ctx, raw_info, raw_context);
}

void ArmNce::HandleHostAlignmentFault(int sig, void * raw_info, void * raw_context)
{
    return g_orig_bus_action.sa_sigaction(sig, static_cast<siginfo_t *>(raw_info), raw_context);
}

void ArmNce::HandleHostAccessFault(int sig, void * raw_info, void * raw_context)
{
    return g_orig_segv_action.sa_sigaction(sig, static_cast<siginfo_t *>(raw_info), raw_context);
}

void ArmNce::HandleHostIllegalInstruction(int sig, void * raw_info, void * raw_context)
{
    const struct sigaction & previous = sig == GuestBreakpointSignal ? g_orig_breakpoint_action : g_orig_illegal_instruction_action;
    siginfo_t * info = static_cast<siginfo_t *>(raw_info);
    if ((previous.sa_flags & SA_SIGINFO) != 0)
    {
        previous.sa_sigaction(sig, info, raw_context);
        return;
    }
    if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN)
    {
        previous.sa_handler(sig);
        return;
    }

    // A signal that was sent, not raised by an instruction, does not come again on return.
    const bool sent = info->si_code <= 0;
    if (sent && previous.sa_handler == SIG_IGN)
    {
        return;
    }
    Common::SigAction(sig, &previous, nullptr);
    if (sent)
    {
        raise(sig);
    }
}

#endif

void ArmNce::LockThread(IKernelThread * thread)
{
    NativeExecutionParameters * thread_params = &thread->GetNativeExecutionParameters();
    LockThreadParameters(thread_params);
}

void ArmNce::UnlockThread(IKernelThread * thread)
{
    NativeExecutionParameters * thread_params = &thread->GetNativeExecutionParameters();
    UnlockThreadParameters(thread_params);
}

#if !defined(__APPLE__)
CpuHaltReason ArmNce::RunThread(IKernelThread * thread)
{
    CpuHaltReason hr = static_cast<CpuHaltReason>(m_guest_ctx.esr_el1.exchange(0));
    if (static_cast<uint32_t>(hr) != 0)
    {
        return hr;
    }

    NativeExecutionParameters * thread_params = &thread->GetNativeExecutionParameters();
    IKernelProcess * process = thread->GetOwnerProcess();
    m_running_thread = thread;
    m_guest_ctx.parent = this;
    thread_params->native_context = &m_guest_ctx;
    thread_params->tpidr_el0 = m_guest_ctx.tpidr_el0;
    thread_params->tpidrro_el0 = m_guest_ctx.tpidrro_el0;
    thread_params->clock_offset = m_system.Timing().NativeClockOffset();
    thread_params->is_running = true;

    const uint64_t trampoline = process ? process->FindPostHandler(m_guest_ctx.pc) : 0;
    if (trampoline != 0)
    {
        hr = ReturnToRunCodeByTrampoline(thread_params, &m_guest_ctx, trampoline);
    }
    else
    {
        hr = ReturnToRunCodeByExceptionLevelChange(m_thread_id, thread_params);
    }

    m_running_thread = nullptr;
    m_guest_ctx.tpidr_el0 = thread_params->tpidr_el0;
    thread_params->native_context = nullptr;
    thread_params->is_running = false;

    return hr;
}

#endif

CpuHaltReason ArmNce::StepThread(IKernelThread * /*thread*/)
{
    return CpuHaltReason::StepThread;
}

uint32_t ArmNce::GetSvcNumber() const
{
    return m_guest_ctx.svc;
}

void ArmNce::GetSvcArguments(uint64_t (&args)[8]) const
{
    for (size_t i = 0; i < 8; i++)
    {
        args[i] = m_guest_ctx.cpu_registers[i];
    }
}

void ArmNce::SetSvcArguments(const uint64_t (&args)[8])
{
    for (size_t i = 0; i < 8; i++)
    {
        m_guest_ctx.cpu_registers[i] = args[i];
    }
}

ArmNce::ArmNce(ICoreSystem & system, bool /*uses_wall_clock*/, IKernelProcess & process, std::size_t core_index) :
    m_system(system),
    m_core_index(core_index)
{
    m_guest_ctx.memory = &process.GetMemory();
    m_guest_ctx.parent = this;
#if defined(__APPLE__)
    uint64_t starts[4]{};
    uint64_t ends[4]{};
    const uint32_t count = process.GetPageTable().GetNceWindows(starts, ends, 4);
    for (uint32_t i = 0; i < count && i < 4; i++)
    {
        m_guest_windows.emplace_back(starts[i], ends[i]);
    }
#endif
}

ArmNce::~ArmNce() = default;

#if !defined(__APPLE__)
void ArmNce::Initialize()
{
    if (m_thread_id == -1)
    {
        m_thread_id = gettid();
#if defined(__ANDROID__)
        // Bionic gives each thread its own IA key, so a guest return address signed on one core would fail to authenticate on another.
        // Frames above this one are nxemu code, built without return address signing, and bionic's thread start, which never returns.
        DisableHostPointerAuthKeys();
#endif
    }

    // Configure signal stack.
    if (!m_stack)
    {
        m_stack = std::make_unique<uint8_t[]>(StackSize);

        stack_t ss{};
        ss.ss_sp = m_stack.get();
        ss.ss_size = StackSize;
        sigaltstack(&ss, nullptr);
    }

    // Set up signals.
    static std::once_flag flag;
    std::call_once(flag, [] {
        using HandlerType = decltype(sigaction::sa_sigaction);

        sigset_t signal_mask;
        sigemptyset(&signal_mask);
        sigaddset(&signal_mask, ReturnToRunCodeByExceptionLevelChangeSignal);
        sigaddset(&signal_mask, BreakFromRunCodeSignal);
        sigaddset(&signal_mask, GuestAlignmentFaultSignal);
        sigaddset(&signal_mask, GuestAccessFaultSignal);
        sigaddset(&signal_mask, GuestIllegalInstructionSignal);
        sigaddset(&signal_mask, GuestBreakpointSignal);

        struct sigaction return_to_run_code_action{};
        return_to_run_code_action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        return_to_run_code_action.sa_sigaction = reinterpret_cast<HandlerType>(&ArmNce::ReturnToRunCodeByExceptionLevelChangeSignalHandler);
        return_to_run_code_action.sa_mask = signal_mask;
        Common::SigAction(ReturnToRunCodeByExceptionLevelChangeSignal, &return_to_run_code_action,
                          &g_orig_return_to_run_code_action);

        struct sigaction break_from_run_code_action{};
        break_from_run_code_action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        break_from_run_code_action.sa_sigaction = reinterpret_cast<HandlerType>(&ArmNce::BreakFromRunCodeSignalHandler);
        break_from_run_code_action.sa_mask = signal_mask;
        Common::SigAction(BreakFromRunCodeSignal, &break_from_run_code_action, &g_orig_break_from_run_code_action);

        struct sigaction alignment_fault_action{};
        alignment_fault_action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        alignment_fault_action.sa_sigaction = reinterpret_cast<HandlerType>(&ArmNce::GuestAlignmentFaultSignalHandler);
        alignment_fault_action.sa_mask = signal_mask;
        Common::SigAction(GuestAlignmentFaultSignal, &alignment_fault_action, &g_orig_alignment_fault_action);

        struct sigaction access_fault_action{};
        access_fault_action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        access_fault_action.sa_sigaction = reinterpret_cast<HandlerType>(&ArmNce::GuestAccessFaultSignalHandler);
        access_fault_action.sa_mask = signal_mask;
        Common::SigAction(GuestAccessFaultSignal, &access_fault_action, &g_orig_segv_action);

        struct sigaction illegal_instruction_action{};
        illegal_instruction_action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        illegal_instruction_action.sa_sigaction = reinterpret_cast<HandlerType>(&ArmNce::GuestIllegalInstructionSignalHandler);
        illegal_instruction_action.sa_mask = signal_mask;
        Common::SigAction(GuestIllegalInstructionSignal, &illegal_instruction_action, &g_orig_illegal_instruction_action);
        Common::SigAction(GuestBreakpointSignal, &illegal_instruction_action, &g_orig_breakpoint_action);
        g_signal_handler_restorer.installed = true;
    });
}

#endif

void ArmNce::SetTpidrroEl0(uint64_t value)
{
    m_guest_ctx.tpidrro_el0 = value;
}

void ArmNce::GetContext(CpuThreadContext & ctx) const
{
    for (size_t i = 0; i < 29; i++)
    {
        ctx.r[i] = m_guest_ctx.cpu_registers[i];
    }
    ctx.fp = m_guest_ctx.cpu_registers[29];
    ctx.lr = m_guest_ctx.cpu_registers[30];
    ctx.sp = m_guest_ctx.sp;
    ctx.pc = m_guest_ctx.pc;
    ctx.pstate = m_guest_ctx.pstate;
    std::memcpy(ctx.v, m_guest_ctx.vector_registers.data(), sizeof(ctx.v));
    ctx.fpcr = m_guest_ctx.fpcr;
    ctx.fpsr = m_guest_ctx.fpsr;
    ctx.tpidr = m_guest_ctx.tpidr_el0;
}

void ArmNce::SetContext(const CpuThreadContext & ctx)
{
    for (size_t i = 0; i < 29; i++)
    {
        m_guest_ctx.cpu_registers[i] = ctx.r[i];
    }
    m_guest_ctx.cpu_registers[29] = ctx.fp;
    m_guest_ctx.cpu_registers[30] = ctx.lr;
    m_guest_ctx.sp = ctx.sp;
    m_guest_ctx.pc = ctx.pc;
    m_guest_ctx.pstate = ctx.pstate;
    std::memcpy(m_guest_ctx.vector_registers.data(), ctx.v, sizeof(ctx.v));
    m_guest_ctx.fpcr = ctx.fpcr;
    m_guest_ctx.fpsr = ctx.fpsr;
    m_guest_ctx.tpidr_el0 = ctx.tpidr;
}

#if !defined(__APPLE__)
void ArmNce::SignalInterrupt(IKernelThread * thread)
{
    constexpr uint64_t BreakLoop = static_cast<uint64_t>(CpuHaltReason::BreakLoop);

    // The core stops for the interrupt already requested. Its sender holds the lock until the core
    // receives it, possibly after a fault that waits on the GPU: waiting here could deadlock.
    if ((m_guest_ctx.esr_el1.fetch_or(BreakLoop) & BreakLoop) != 0)
    {
        return;
    }

    NativeExecutionParameters * params = &thread->GetNativeExecutionParameters();
    LockThreadParameters(params);

    if (params->is_running)
    {
        syscall(SYS_tkill, m_thread_id, BreakFromRunCodeSignal);
    }
    else
    {
        UnlockThreadParameters(params);
    }
}

#endif

void ArmNce::ClearInstructionCache()
{
    // TODO: This is not possible to implement correctly on Linux because
    // we do not have any access to ic iallu.

    // Require accesses to complete.
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void ArmNce::InvalidateCacheRange(uint64_t addr, uint64_t size)
{
#if defined(__APPLE__)
    // The kernel also invalidates code after unmapping/reprotecting it. Darwin's
    // cache routine faults on inaccessible pages, so visit only live readable spans.
    const uint64_t end = size > UINT64_MAX - addr ? UINT64_MAX : addr + size;
    while (addr < end)
    {
        mach_vm_address_t region = addr;
        mach_vm_size_t length{};
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object{};
        const auto result = mach_vm_region(mach_task_self(), &region, &length,
            VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (object) mach_port_deallocate(mach_task_self(), object);
        if (result != KERN_SUCCESS || region >= end || length == 0) break;
        const auto begin = std::max<uint64_t>(addr, region);
        const auto region_end = length > end - region ? end : region + length;
        if (info.protection & VM_PROT_READ)
            sys_icache_invalidate(reinterpret_cast<void*>(begin), region_end - begin);
        addr = region_end;
    }
#else
    (void)addr;
    (void)size;
#endif
    this->ClearInstructionCache();
}

void ArmNce::Release()
{
    delete this;
}

} // namespace Core
