// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cpu_settings.h"
#include "common/literals.h"
#include <array>
#include <cstdint>
#include "arm_dynarmic.h"
#include "arm_dynarmic_32.h"
#include "host_float_mode.h"
#include "dynarmic_cp15.h"
#include "exclusive_monitor_interface.h"
#include <yuzu_common/page_table.h>
#include <yuzu_common/logging/log.h>
#include <common/asserts.h>
#include "yuzu_common/guest_write_journal.h"

using namespace Common::Literals;

class DynarmicCallbacks32 : public Dynarmic::A32::UserCallbacks
{
public:
    explicit DynarmicCallbacks32(ArmDynarmic32 & parent, IKernelProcess & process) :
        m_parent{parent}, 
        m_memory(process.GetMemory()),
        m_process(process),
        m_debugger_enabled{parent.m_system.DebuggerEnabled()},
        m_check_memory_access{m_debugger_enabled || !cpuSettings.cpuopt_ignore_memory_aborts}
    {
    }

    uint8_t MemoryRead8(uint32_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Read);
        return m_memory.Read8(vaddr);
    }
    uint16_t MemoryRead16(uint32_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Read);
        return m_memory.Read16(vaddr);
    }
    uint32_t MemoryRead32(uint32_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Read);
        return m_memory.Read32(vaddr);
    }
    uint64_t MemoryRead64(uint32_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Read);
        return m_memory.Read64(vaddr);
    }
    std::optional<uint32_t> MemoryReadCode(uint32_t vaddr) override
    {
        if (!m_memory.IsValidVirtualAddressRange(vaddr, sizeof(uint32_t)))
        {
            return std::nullopt;
        }
        return m_memory.Read32(vaddr);
    }

    void MemoryWrite8(uint32_t vaddr, uint8_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Write))
        {
            m_memory.Write8(vaddr, value);
        }
    }
    void MemoryWrite16(uint32_t vaddr, uint16_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Write))
        {
            m_memory.Write16(vaddr, value);
        }
    }
    void MemoryWrite32(uint32_t vaddr, uint32_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Write))
        {
            m_memory.Write32(vaddr, value);
        }
    }
    void MemoryWrite64(uint32_t vaddr, uint64_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Write))
        {
            m_memory.Write64(vaddr, value);
        }
    }

    bool MemoryWriteExclusive8(uint32_t vaddr, uint8_t value, uint8_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive8(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(uint32_t vaddr, uint16_t value, uint16_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive16(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(uint32_t vaddr, uint32_t value, uint32_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive32(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(uint32_t vaddr, uint64_t value, uint64_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive64(vaddr, value, expected);
    }

    void InterpreterFallback(uint32_t pc, std::size_t num_instructions) override
    {
        m_process.LogBacktrace(m_parent);
        LOG_ERROR(Core_ARM, "Unimplemented instruction at {:#010x} for {} instructions (code = {:#010x})", pc, num_instructions, m_memory.Read32(pc));
    }

    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception exception) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        switch (exception)
        {
        case Dynarmic::A32::Exception::NoExecuteFault:
            LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#010x}", pc);
            ReturnException(pc, CpuHaltReason::PrefetchAbort);
            return;
        default:
            if (m_debugger_enabled)
            {
                ReturnException(pc, CpuHaltReason::InstructionBreakpoint);
                return;
            }

            m_process.LogBacktrace(m_parent);
            LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:#010x}, code = {:#010x}, thumb = {})", exception, pc, m_memory.Read32(pc), m_parent.IsInThumbMode());
        }
    }

    void CallSVC(uint32_t swi) override
    {
        m_parent.m_svc_swi = swi;
        m_parent.m_jit->HaltExecution(CpuHaltReason::SupervisorCall);
    }

    void AddTicks(uint64_t ticks) override
    {
        ASSERT_MSG(!m_parent.m_uses_wall_clock, "Dynarmic ticking disabled");

        // Divide the number of ticks by the amount of CPU cores. TODO(Subv): This yields only a
        // rough approximation of the amount of executed ticks in the system, it may be thrown off
        // if not all cores are doing a similar amount of work. Instead of doing this, we should
        // device a way so that timing is consistent across all cores without increasing the ticks 4
        // times.
        uint64_t amortized_ticks = ticks / Hardware::NUM_CPU_CORES;
        // Always execute at least one tick.
        amortized_ticks = std::max<uint64_t>(amortized_ticks, 1);

        m_parent.m_system.Timing().AddTicks(amortized_ticks);
    }

    uint64_t GetTicksRemaining() override
    {
        ASSERT_MSG(!m_parent.m_uses_wall_clock, "Dynarmic ticking disabled");

        return std::max<int64_t>(m_parent.m_system.Timing().GetDowncount(), 0);
    }

    bool CheckMemoryAccess(uint64_t addr, uint64_t size, CpuDebugWatchpointType /*type*/)
    {
        if (!m_check_memory_access)
        {
            return true;
        }

        if (!m_memory.IsValidVirtualAddressRange(addr, size))
        {
            LOG_CRITICAL(Core_ARM, "Stopping execution due to unmapped memory access at {:#x}", addr);
            m_parent.m_jit->HaltExecution(CpuHaltReason::PrefetchAbort);
            return false;
        }

        if (!m_debugger_enabled)
        {
            return true;
        }

        UNIMPLEMENTED();
        return true;
    }

    void ReturnException(uint32_t pc, CpuHaltReason hr)
    {
        m_parent.GetContext(m_parent.m_breakpoint_context);
        m_parent.m_breakpoint_context.pc = pc;
        m_parent.m_breakpoint_context.r[15] = pc;
        m_parent.m_jit->HaltExecution(hr);
    }

    ArmDynarmic32 & m_parent;
    IMemory & m_memory;
    IKernelProcess & m_process;
    const bool m_debugger_enabled{};
    const bool m_check_memory_access{};
    static constexpr uint64_t MinimumRunCycles = 10000U;
};

std::shared_ptr<Dynarmic::A32::Jit> ArmDynarmic32::MakeJit(IKernelProcess & process) const
{
    IKProcessPageTable & page_table = process.GetPageTable();

    Dynarmic::A32::UserConfig config;
    config.callbacks = m_cb.get();
    config.host_mxcsr = &m_host_mxcsr;
    config.coprocessors[15] = m_cp15;
    config.define_unpredictable_behaviour = true;

    constexpr size_t PageBits = 12;
    constexpr size_t NumPageTableEntries = 1 << (32 - PageBits);

    config.page_table = reinterpret_cast<std::array<std::uint8_t *, NumPageTableEntries> *>(page_table.PageTable());
    config.absolute_offset_page_table = true;
    config.page_table_pointer_mask_bits = Common::PageTable::ATTRIBUTE_BITS;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;

    config.fastmem_pointer = page_table.FastmemArena();
    config.write_track_map = page_table.WriteTrackMap(config.write_track_l2_offset, config.write_track_l1_offset);

    config.fastmem_exclusive_access = config.fastmem_pointer != nullptr;
    config.recompile_on_exclusive_fastmem_failure = true;

    // Multi-process state
    config.processor_id = m_core_index;
    config.global_monitor = &m_monitor;

    // Timing
    config.wall_clock_cntpct = m_uses_wall_clock;
    config.enable_cycle_counting = !m_uses_wall_clock;

    // Code cache size
#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    config.code_cache_size = 128_MiB;
#else
    config.code_cache_size = 512_MiB;
#endif

    // Allow memory fault handling to work
    if (m_system.DebuggerEnabled()) 
    {
        config.check_halt_on_memory_access = true;
    }

#if !defined(NDEBUG)
    config.optimizations &= ~Dynarmic::OptimizationFlag::DisableVerification;
#endif

    // Safe optimizations
    if (cpuSettings.cpu_debug_mode)
    {
        config.optimizations &= ~Dynarmic::OptimizationFlag::DisableVerification;
        if (!cpuSettings.cpuopt_page_tables)
        {
            config.page_table = nullptr;
        }
        if (!cpuSettings.cpuopt_block_linking)
        {
            config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
        }
        if (!cpuSettings.cpuopt_return_stack_buffer)
        {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ReturnStackBuffer;
        }
        if (!cpuSettings.cpuopt_fast_dispatcher)
        {
            config.optimizations &= ~Dynarmic::OptimizationFlag::FastDispatch;
        }
        if (!cpuSettings.cpuopt_context_elimination)
        {
            config.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        if (!cpuSettings.cpuopt_const_prop)
        {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ConstProp;
        }
        if (!cpuSettings.cpuopt_misc_ir)
        {
            config.optimizations &= ~Dynarmic::OptimizationFlag::MiscIROpt;
        }
        if (!cpuSettings.cpuopt_reduce_misalign_checks)
        {
            config.only_detect_misalignment_via_page_table_on_page_boundary = false;
        }
        if (!cpuSettings.cpuopt_fastmem)
        {
            config.fastmem_pointer = nullptr;
            config.fastmem_exclusive_access = false;
        }
        if (!cpuSettings.cpuopt_fastmem_exclusives)
        {
            config.fastmem_exclusive_access = false;
        }
        if (!cpuSettings.cpuopt_recompile_exclusives)
        {
            config.recompile_on_exclusive_fastmem_failure = false;
        }
        if (!cpuSettings.cpuopt_ignore_memory_aborts)
        {
            config.check_halt_on_memory_access = true;
        }
    }
    else
    {
        // Unsafe optimizations
        if (cpuSettings.cpu_accuracy == CpuAccuracy::Unsafe)
        {
            config.unsafe_optimizations = true;
            if (cpuSettings.cpuopt_unsafe_unfuse_fma)
            {
                config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
            }
            if (cpuSettings.cpuopt_unsafe_reduce_fp_error)
            {
                config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
            }
            if (cpuSettings.cpuopt_unsafe_ignore_standard_fpcr)
            {
                config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue;
            }
            if (cpuSettings.cpuopt_unsafe_inaccurate_nan)
            {
                config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
            }
            if (cpuSettings.cpuopt_unsafe_ignore_global_monitor)
            {
                config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
            }
        }

        // Curated optimizations
        if (cpuSettings.cpu_accuracy == CpuAccuracy::Auto)
        {
            config.unsafe_optimizations = true;
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue;
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }

        // Paranoia mode for debugging optimizations
        if (cpuSettings.cpu_accuracy == CpuAccuracy::Paranoid)
        {
            config.unsafe_optimizations = false;
            config.optimizations = Dynarmic::no_optimizations;
        }
    }

    // Diag menu (test builds), as in the A64 JIT
    if (Common::GuestWriteJournal::EnvFlag("NXEMU_DIAG_JIT_GLOBAL_MONITOR", false))
    {
        config.optimizations &= ~Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    }
    if (Common::GuestWriteJournal::EnvFlag("NXEMU_DIAG_JIT_FUSED_FMA", false))
    {
        config.optimizations &= ~Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
    }

    return std::make_unique<Dynarmic::A32::Jit>(config);
}

static std::pair<uint32_t, uint32_t> FpscrToFpsrFpcr(uint32_t fpscr) {
    // FPSCR bits [31:27] are mapped to FPSR[31:27].
    // FPSCR bit [7] is mapped to FPSR[7].
    // FPSCR bits [4:0] are mapped to FPSR[4:0].
    const uint32_t nzcv = fpscr & 0xf8000000;
    const uint32_t idc = fpscr & 0x80;
    const uint32_t fiq = fpscr & 0x1f;
    const uint32_t fpsr = nzcv | idc | fiq;

    // FPSCR bits [26:15] are mapped to FPCR[26:15].
    // FPSCR bits [12:8] are mapped to FPCR[12:8].
    const uint32_t round = fpscr & 0x7ff8000;
    const uint32_t trap = fpscr & 0x1f00;
    const uint32_t fpcr = round | trap;

    return {fpsr, fpcr};
}

static uint32_t FpsrFpcrToFpscr(uint64_t fpsr, uint64_t fpcr) {
    auto [s, c] = FpscrToFpsrFpcr(static_cast<uint32_t>(fpsr | fpcr));
    return s | c;
}

bool ArmDynarmic32::IsInThumbMode() const {
    return (m_jit->Cpsr() & 0x20) != 0;
}

void ArmDynarmic32::Initialize()
{
}

ProcessorArchitecture ArmDynarmic32::GetArchitecture() const
{
    return ProcessorArchitecture::AArch32;
}

CpuHaltReason ArmDynarmic32::RunThread(IKernelThread * thread)
{
    ScopedJitExecution sj(thread->GetOwnerProcess());
    m_host_mxcsr = HostFloatMode::Current();

    m_jit->ClearExclusiveState();
    return m_jit->Run();
}

CpuHaltReason ArmDynarmic32::StepThread(IKernelThread * thread)
{
    ScopedJitExecution sj(thread->GetOwnerProcess());
    m_host_mxcsr = HostFloatMode::Current();

    m_jit->ClearExclusiveState();
    return m_jit->Step();
}

void ArmDynarmic32::LockThread(IKernelThread * /*thread*/)
{
}

void ArmDynarmic32::UnlockThread(IKernelThread * /*thread*/)
{
}

uint32_t ArmDynarmic32::GetSvcNumber() const
{
    return m_svc_swi;
}

void ArmDynarmic32::GetSvcArguments(uint64_t (&args)[8]) const
{
    Dynarmic::A32::Jit & j = *m_jit;
    auto & gpr = j.Regs();

    for (size_t i = 0, n = sizeof(args) / sizeof(args[0]); i < n; i++)
    {
        args[i] = gpr[i];
    }
}

void ArmDynarmic32::SetSvcArguments(const uint64_t (&args)[8])
{
    Dynarmic::A32::Jit & j = *m_jit;
    auto & gpr = j.Regs();

    for (size_t i = 0, n = sizeof(args) / sizeof(args[0]); i < n; i++)
    {
        gpr[i] = static_cast<uint32_t>(args[i]);
    }
}

const CpuDebugWatchpoint * ArmDynarmic32::HaltedWatchpoint() const
{
    return m_halted_watchpoint;
}

void ArmDynarmic32::RewindBreakpointInstruction()
{
    this->SetContext(m_breakpoint_context);
}

void ArmDynarmic32::SetWatchpointArray(const CpuDebugWatchpoint * watchpoints, uint32_t count)
{
    for (uint32_t i = 0, n = count < (uint32_t)m_watchpoints.size() ? count : (uint32_t)m_watchpoints.size(); i < n; i++)
    {
        m_watchpoints[i] = watchpoints[i];
    }
}

ArmDynarmic32::ArmDynarmic32(ICoreSystem & system, bool uses_wall_clock, IKernelProcess & process, Dynarmic::ExclusiveMonitor & monitor, uint32_t core_index) :
    m_system{system}, 
    m_monitor{monitor},
    m_cb(std::make_unique<DynarmicCallbacks32>(*this, process)),
    m_cp15(std::make_shared<Core::DynarmicCP15>(*this)), 
    m_core_index{core_index},
    m_uses_wall_clock(uses_wall_clock)
{
    m_jit = MakeJit(process);
    ScopedJitExecution::RegisterHandler();
}

ArmDynarmic32::~ArmDynarmic32() = default;

void ArmDynarmic32::SetTpidrroEl0(uint64_t value)
{
    m_cp15->uro = static_cast<uint32_t>(value);
}

void ArmDynarmic32::GetContext(CpuThreadContext & ctx) const
{
    Dynarmic::A32::Jit & j = *m_jit;
    auto & gpr = j.Regs();
    auto & fpr = j.ExtRegs();

    for (size_t i = 0; i < 16; i++)
    {
        ctx.r[i] = gpr[i];
    }

    ctx.fp = gpr[11];
    ctx.sp = gpr[13];
    ctx.lr = gpr[14];
    ctx.pc = gpr[15];
    ctx.pstate = j.Cpsr();

    static_assert(sizeof(fpr) <= sizeof(ctx.v));
    std::memcpy(ctx.v, &fpr, sizeof(fpr));

    auto [fpsr, fpcr] = FpscrToFpsrFpcr(j.Fpscr());
    ctx.fpcr = fpcr;
    ctx.fpsr = fpsr;
    ctx.tpidr = m_cp15->uprw;
}

void ArmDynarmic32::SetContext(const CpuThreadContext & ctx)
{
    Dynarmic::A32::Jit & j = *m_jit;
    auto & gpr = j.Regs();
    auto & fpr = j.ExtRegs();

    for (size_t i = 0; i < 16; i++)
    {
        gpr[i] = static_cast<uint32_t>(ctx.r[i]);
    }

    j.SetCpsr(ctx.pstate);

    static_assert(sizeof(fpr) <= sizeof(ctx.v));
    std::memcpy(&fpr, ctx.v, sizeof(fpr));

    j.SetFpscr(FpsrFpcrToFpscr(ctx.fpsr, ctx.fpcr));
    m_cp15->uprw = static_cast<uint32_t>(ctx.tpidr);
}

void ArmDynarmic32::SignalInterrupt(IKernelThread * /*thread*/)
{
    m_jit->HaltExecution(CpuHaltReason::BreakLoop);
}

void ArmDynarmic32::ClearInstructionCache()
{
    m_jit->ClearCache();
}

void ArmDynarmic32::InvalidateCacheRange(uint64_t addr, uint64_t size)
{
    m_jit->InvalidateCacheRange(static_cast<uint32_t>(addr), size);
}

void ArmDynarmic32::Release()
{
    delete this;
}

CpuBackend ArmDynarmic32::GetBackend() const
{
    return CpuBackend::Dynarmic;
}

const void * ArmDynarmic32::InstructionCacheIdentity() const
{
    return this;
}

