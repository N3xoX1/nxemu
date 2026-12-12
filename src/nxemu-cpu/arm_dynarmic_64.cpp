// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cpu_settings.h"
#include <array>
#include <atomic>
#include <limits>
#include "yuzu_common/scope_exit.h"
#include <yuzu_common/logging/log.h>
#include "arm_dynarmic.h"
#include "arm_dynarmic_64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include <common/maths.h>
#include <yuzu_common/page_table.h>
#include <yuzu_common/hardware_properties.h>
#include "yuzu_common/literals.h"
#include "yuzu_common/yuzu_assert.h"
#include "yuzu_common/guest_write_journal.h"

extern IModuleNotification * g_notify;

using Vector = Dynarmic::A64::Vector;
using namespace Common::Literals;

class DynarmicCallbacks64 :
    public Dynarmic::A64::UserCallbacks
{
public:
    explicit DynarmicCallbacks64(ArmDynarmic64 & parent, ICoreSystem & system, IKernelProcess & process) :
        m_parent{parent}, 
        m_memory(process.GetMemory()),
        m_system(system),
        m_process(process),
        m_debugger_enabled{system.DebuggerEnabled()},
        m_check_memory_access{m_debugger_enabled || !cpuSettings.cpuopt_ignore_memory_aborts}
    {
    }

    uint8_t MemoryRead8(uint64_t vaddr) override
    {
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read8(vaddr);
    }
    uint16_t MemoryRead16(uint64_t vaddr) override
    {
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read16(vaddr);
    }
    uint32_t MemoryRead32(uint64_t vaddr) override
    {
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read32(vaddr);
    }
    uint64_t MemoryRead64(uint64_t vaddr) override
    {
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read64(vaddr);
    }
    void OnCompilation(bool compiling) override
    {
        m_system.Timing().CpuCompilation(m_parent.m_coreIndex, compiling);
    }
    std::optional<u32> MemoryReadCode(uint64_t vaddr) override
    {
        if (!m_memory.IsValidVirtualAddressRange(vaddr, sizeof(u32)))
        {
            return std::nullopt;
        }

        const uint64_t page_addr = vaddr & ~CODE_PAGE_MASK;
        const uint64_t code_epoch = s_code_epoch.load(std::memory_order_acquire);
        if (m_last_code_page != page_addr || m_code_epoch != code_epoch)
        {
            if (!m_memory.ReadBlock(page_addr, m_cached_code_page.data(), CODE_PAGE_SIZE))
            {
                return m_memory.Read32(vaddr);
            }
            m_last_code_page = page_addr;
            m_code_epoch = code_epoch;
        }

        return m_cached_code_page[(vaddr & CODE_PAGE_MASK) / sizeof(u32)];
    }

    void InstructionSynchronizationBarrierRaised() override
    {
        InvalidateCodePageCache();
    }
    Vector MemoryRead128(uint64_t vaddr) override
    {
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 16, CpuDebugWatchpointType::Read))
        {
            return {};
        }
        return {m_memory.Read64(vaddr), m_memory.Read64(vaddr + 8)};
    }

    void MemoryWrite8(uint64_t vaddr, uint8_t value) override
    {
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Write))
        {
            m_memory.Write8(vaddr, value);
        }
    }

    void MemoryWrite16(uint64_t vaddr, uint16_t value) override
    {
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Write))
        {
            m_memory.Write16(vaddr, value);
        }
    }

    void MemoryWrite32(uint64_t vaddr, uint32_t value) override
    {
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Write))
        {
            m_memory.Write32(vaddr, value);
        }
    }
    void MemoryWrite64(uint64_t vaddr, uint64_t value) override
    {
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Write))
        {
            m_memory.Write64(vaddr, value);
        }
    }
    void MemoryWrite128(uint64_t vaddr, Vector value) override
    {
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 16, CpuDebugWatchpointType::Write))
        {
            m_memory.Write64(vaddr, value[0]);
            m_memory.Write64(vaddr + 8, value[1]);
        }
    }

    bool MemoryWriteExclusive8(u64 vaddr, std::uint8_t value, std::uint8_t expected) override
    {
        return CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive8(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(u64 vaddr, std::uint16_t value, std::uint16_t expected) override
    {
        return CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive16(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(u64 vaddr, std::uint32_t value, std::uint32_t expected) override
    {
        return CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive32(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(u64 vaddr, std::uint64_t value, std::uint64_t expected) override
    {
        return CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive64(vaddr, value, expected);
    }
    bool MemoryWriteExclusive128(uint64_t vaddr, Vector value, Vector expected) override
    {
        return CheckMemoryAccess(vaddr, 16, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive128(vaddr, value[1], value[0], expected[1], expected[0]);
    }

    void InterpreterFallback(uint64_t /*pc*/, std::size_t /*num_instructions*/) override
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
    }

    void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, uint64_t value) override
    {
        InvalidateCodePageCache();
        switch (op)
        {
        case Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU:
        {
            static constexpr u64 ICACHE_LINE_SIZE = 64;

            const u64 cache_line_start = value & ~(ICACHE_LINE_SIZE - 1);
            m_parent.InvalidateCacheRange(cache_line_start, ICACHE_LINE_SIZE);
            break;
        }
        case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoU:
            m_parent.ClearInstructionCache();
            break;
        case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoUInnerSharable:
        default:
            LOG_DEBUG(Core_ARM, "Unprocesseed instruction cache operation: {}", op);
            break;
        }

        m_parent.m_jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
    }

    void ExceptionRaised(uint64_t pc, Dynarmic::A64::Exception exception) override
    {
        switch (exception)
        {
        case Dynarmic::A64::Exception::WaitForInterrupt:
        case Dynarmic::A64::Exception::WaitForEvent:
        case Dynarmic::A64::Exception::SendEvent:
        case Dynarmic::A64::Exception::SendEventLocal:
        case Dynarmic::A64::Exception::Yield:
            return;
        case Dynarmic::A64::Exception::NoExecuteFault:
            LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#016x}", pc);
            ReturnException(pc, TranslateDynarmicHaltReason(CpuHaltReason::PrefetchAbort));
            return;
        default:
            if (m_debugger_enabled)
            {
                g_notify->BreakPoint(__FILE__, __LINE__);
            }
            else
            {
                m_process.LogBacktrace(m_parent);
                LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X})", static_cast<std::size_t>(exception), pc, m_memory.Read32(pc));
            }
        }
    }

    void CallSVC(uint32_t svc) override
    {
        m_parent.m_svc = svc;
        m_parent.m_jit->HaltExecution(TranslateDynarmicHaltReason(CpuHaltReason::SupervisorCall));
    }

    void AddTicks(uint64_t ticks) override
    {
        ASSERT_MSG(!m_parent.m_uses_wall_clock, "Dynarmic ticking disabled");

        uint64_t amortized_ticks = ticks / Hardware::NUM_CPU_CORES;
        amortized_ticks = std::max<uint64_t>(amortized_ticks, 1);
        m_parent.m_system.Timing().AddTicks(amortized_ticks);
    }

    uint64_t GetTicksRemaining() override
    {
        ASSERT_MSG(!m_parent.m_uses_wall_clock, "Dynarmic ticking disabled");

        return std::max<int64_t>(m_parent.m_system.Timing().GetDowncount(), 0);
    }

    uint64_t GetCNTPCT() override
    {
        return m_parent.m_system.Timing().GetClockTicks();
    }

    void InvalidateCodePageCache()
    {
        m_last_code_page = INVALID_CODE_PAGE;
    }

    // The cores of a process share compiled code, so a core must not compile from a page it read
    // before another core invalidated code
    static void InvalidateAllCodePageCaches()
    {
        s_code_epoch.fetch_add(1, std::memory_order_release);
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
            m_parent.m_jit->HaltExecution(TranslateDynarmicHaltReason(CpuHaltReason::DataAbort));
            return false;
        }
        if (!m_debugger_enabled)
        {
            return true;
        }
        UNIMPLEMENTED();
        return true;
    }

    void ReturnException(uint64_t pc, Dynarmic::HaltReason reason)
    {
        m_parent.GetContext(m_parent.m_breakpoint_context);
        m_parent.m_breakpoint_context.pc = pc;
        m_parent.m_jit->HaltExecution(reason);
    }

    static constexpr uint64_t CODE_PAGE_SIZE = 0x1000;
    static constexpr uint64_t CODE_PAGE_MASK = CODE_PAGE_SIZE - 1;
    static constexpr uint64_t INVALID_CODE_PAGE = std::numeric_limits<uint64_t>::max();

    static inline std::atomic<uint64_t> s_code_epoch{0};

    std::array<u32, CODE_PAGE_SIZE / sizeof(u32)> m_cached_code_page{};
    uint64_t m_last_code_page = INVALID_CODE_PAGE;
    uint64_t m_code_epoch = 0;

    ArmDynarmic64 & m_parent;
    IMemory & m_memory;
    ICoreSystem & m_system;
    IKernelProcess & m_process;
    uint64_t m_tpidrro_el0{};
    uint64_t m_tpidr_el0{};
    const bool m_debugger_enabled{};
    const bool m_check_memory_access{};
};

ArmDynarmic64::ArmDynarmic64(ICoreSystem & system, bool uses_wall_clock, IKernelProcess & process, Dynarmic::ExclusiveMonitor & monitor, uint32_t core_index) :
    m_jit(nullptr),
    m_cb(std::make_unique<DynarmicCallbacks64>(*this, system, process)),
    m_uses_wall_clock(uses_wall_clock),
    m_system(system),
    m_monitor(monitor),
    m_svc(0),
    m_process(process),
    m_coreIndex(core_index)
{
    // Compilation and CPU-run boundaries keep device deadlines in guest time,
    // independently of the optional HLE service CPU-cost accounting.
    m_track_guest_clock = m_uses_wall_clock;
    m_jit = MakeJit(process);
    ScopedJitExecution::RegisterHandler();
}

ArmDynarmic64::~ArmDynarmic64()
{
    // The shared code cache may still use the callbacks until the jit is detached
    m_jit.reset();
}

std::shared_ptr<Dynarmic::A64::Jit> ArmDynarmic64::MakeJit(IKernelProcess & process) const
{
    IKProcessPageTable & page_table = process.GetPageTable();

    Dynarmic::A64::UserConfig config;

    // Callbacks
    config.callbacks = m_cb.get();

    // Memory
    config.page_table = page_table.PageTable();
    config.page_table_address_space_bits = page_table.GetAddressSpaceWidth();
    config.page_table_pointer_mask_bits = Common::PageTable::ATTRIBUTE_BITS;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;

    config.fastmem_pointer = page_table.FastmemArena();
    config.write_track_map = page_table.WriteTrackMap(config.write_track_l2_offset, config.write_track_l1_offset);
    config.fastmem_address_space_bits = page_table.GetAddressSpaceWidth();
    config.silently_mirror_fastmem = false;

    config.fastmem_exclusive_access = config.fastmem_pointer != nullptr;
    config.recompile_on_exclusive_fastmem_failure = true;

    // Multi-process state
    config.processor_id = m_coreIndex;
    config.global_monitor = &m_monitor;

    // System registers
    config.tpidrro_el0 = &m_cb->m_tpidrro_el0;
    config.tpidr_el0 = &m_cb->m_tpidr_el0;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = Hardware::CNTFREQ;

    // Unpredictable instructions
    config.define_unpredictable_behaviour = true;

    // Timing
    config.wall_clock_cntpct = m_uses_wall_clock;
    config.enable_cycle_counting = !m_uses_wall_clock;
    config.notify_compilation = m_track_guest_clock;

    // Code cache size
#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    config.code_cache_size = 128_MiB;
#else
    // Committed as code is emitted. Jumps inside the cache are rel32, so it stays below 2 GiB.
    config.code_cache_size = 1024_MiB;
#endif
    config.share_code_cache_key = &process;

    // Allow memory fault handling to work
    config.check_halt_on_memory_access = m_cb->m_check_memory_access;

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
            if (cpuSettings.cpuopt_unsafe_inaccurate_nan)
            {
                config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
            }
            if (cpuSettings.cpuopt_unsafe_fastmem_check)
            {
                config.fastmem_address_space_bits = 64;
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
            config.fastmem_address_space_bits = 64;
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }

        // Paranoia mode for debugging optimizations
        if (cpuSettings.cpu_accuracy == CpuAccuracy::Paranoid)
        {
            config.unsafe_optimizations = false;
            config.optimizations = Dynarmic::no_optimizations;
        }
    }

    // Diag menu (test builds): take the Automatic shortcuts and the NXEmu JIT changes out one by one
    namespace J = Common::GuestWriteJournal;
    if (J::EnvFlag("NXEMU_DIAG_JIT_GLOBAL_MONITOR", false))
    {
        config.optimizations &= ~Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    }
    if (J::EnvFlag("NXEMU_DIAG_JIT_FASTMEM_CHECK", false) && config.fastmem_address_space_bits == 64)
    {
        config.fastmem_address_space_bits = 36;
    }
    if (J::EnvFlag("NXEMU_DIAG_JIT_FUSED_FMA", false))
    {
        config.optimizations &= ~Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
    }
    if (J::EnvFlag("NXEMU_DIAG_JIT_NO_FOLD", false))
    {
        config.test_variant |= 4096;
    }
    if (J::EnvFlag("NXEMU_DIAG_JIT_BASELINE", false))
    {
        // Every "code generation before" test variant bit of the x64 backend (see emit_x64.h,
        // a64_emit_x64.cpp, reg_alloc.cpp); bits 2, 4, 128 and 131072 are not optimizations
        config.test_variant |= 1u | 8u | 16u | 32u | 64u | 256u | 512u | 1024u | 2048u | 4096u | 8192u | 16384u | 32768u;
    }
    {
        const auto has = [&config](Dynarmic::OptimizationFlag flag) {
            return (config.optimizations & flag) != Dynarmic::no_optimizations;
        };
        LOG_WARNING(Core_ARM,
                    "[diag] A64 JIT config: accuracy={} unsafe_optimizations={} unfuse_fma={} ignore_global_monitor={} "
                    "fastmem={} fastmem_bits={} fastmem_exclusives={} recompile_exclusives={} test_variant={:#x} "
                    "block_linking={} rsb={} fast_dispatch={} getset_elim={} const_prop={} misc_ir={} debug_mode={}",
                    static_cast<int>(cpuSettings.cpu_accuracy), config.unsafe_optimizations,
                    has(Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA), has(Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor),
                    config.fastmem_pointer != nullptr, config.fastmem_address_space_bits, config.fastmem_exclusive_access,
                    config.recompile_on_exclusive_fastmem_failure, config.test_variant,
                    has(Dynarmic::OptimizationFlag::BlockLinking), has(Dynarmic::OptimizationFlag::ReturnStackBuffer),
                    has(Dynarmic::OptimizationFlag::FastDispatch), has(Dynarmic::OptimizationFlag::GetSetElimination),
                    has(Dynarmic::OptimizationFlag::ConstProp), has(Dynarmic::OptimizationFlag::MiscIROpt), cpuSettings.cpu_debug_mode);
    }

    return std::make_shared<Dynarmic::A64::Jit>(config);
}

void ArmDynarmic64::Initialize()
{
}

ProcessorArchitecture ArmDynarmic64::GetArchitecture() const
{
    return ProcessorArchitecture::AArch64;
}

CpuHaltReason ArmDynarmic64::RunThread(IKernelThread * thread)
{
    ScopedJitExecution sj(thread->GetOwnerProcess());

    m_jit->ClearExclusiveState();
    const auto result = [&] {
        if (m_track_guest_clock) m_system.Timing().BeginCpuRun(m_coreIndex);
        SCOPE_EXIT {
            if (m_track_guest_clock) m_system.Timing().EndCpuRun(m_coreIndex);
        };
        return m_jit->Run();
    }();
    return TranslateHaltReason(result);
}


CpuHaltReason ArmDynarmic64::StepThread(IKernelThread * thread)
{
    ScopedJitExecution sj(thread->GetOwnerProcess());

    m_jit->ClearExclusiveState();
    const auto result = [&] {
        if (m_track_guest_clock) m_system.Timing().BeginCpuRun(m_coreIndex);
        SCOPE_EXIT {
            if (m_track_guest_clock) m_system.Timing().EndCpuRun(m_coreIndex);
        };
        return m_jit->Step();
    }();
    return TranslateHaltReason(result);
}

void ArmDynarmic64::LockThread(IKernelThread * /*thread*/)
{
}

void ArmDynarmic64::UnlockThread(IKernelThread * /*thread*/)
{
}

uint32_t ArmDynarmic64::GetSvcNumber() const
{
    return m_svc;
}

void ArmDynarmic64::GetSvcArguments(uint64_t (&args)[8]) const
{
    Dynarmic::A64::Jit & j = *m_jit;
    for (size_t i = 0, n = sizeof(args) / sizeof(args[0]); i < n; i++)
    {
        args[i] = j.GetRegister(i);
    }
}

void ArmDynarmic64::SetSvcArguments(const uint64_t (&args)[8])
{
    Dynarmic::A64::Jit & j = *m_jit;
    for (size_t i = 0, n = sizeof(args) / sizeof(args[0]); i < n; i++)
    {
        j.SetRegister(i, args[i]);
    }
}

const CpuDebugWatchpoint * ArmDynarmic64::HaltedWatchpoint() const
{
    return m_halted_watchpoint;
}

void ArmDynarmic64::RewindBreakpointInstruction()
{
    this->SetContext(m_breakpoint_context);
}

void ArmDynarmic64::SetTpidrroEl0(u64 value)
{
    m_cb->m_tpidrro_el0 = value;
}

void ArmDynarmic64::GetContext(CpuThreadContext & ctx) const
{
    Dynarmic::A64::Jit& j = *m_jit;
    auto gpr = j.GetRegisters();

    // TODO: this is inconvenient
    for (size_t i = 0; i < 29; i++)
    {
        ctx.r[i] = gpr[i];
    }
    ctx.fp = gpr[29];
    ctx.lr = gpr[30];

    ctx.sp = j.GetSP();
    ctx.pc = j.GetPC();
    ctx.pstate = j.GetPstate();
    memcpy(ctx.v, j.GetVectorData(), sizeof(ctx.v));
    ctx.fpcr = j.GetFpcr();
    ctx.fpsr = j.GetFpsr();
    ctx.tpidr = m_cb->m_tpidr_el0;
}

void ArmDynarmic64::SetContext(const CpuThreadContext & ctx)
{
    Dynarmic::A64::Jit& j = *m_jit;

    // TODO: this is inconvenient
    std::array<u64, 31> gpr;

    for (size_t i = 0; i < 29; i++)
    {
        gpr[i] = ctx.r[i];
    }
    gpr[29] = ctx.fp;
    gpr[30] = ctx.lr;

    j.SetRegisters(gpr);
    j.SetSP(ctx.sp);
    j.SetPC(ctx.pc);
    j.SetPstate(ctx.pstate);
    memcpy(j.GetVectorData(), ctx.v, sizeof(ctx.v));
    j.SetFpcr(ctx.fpcr);
    j.SetFpsr(ctx.fpsr);
    m_cb->m_tpidr_el0 = ctx.tpidr;
}

void ArmDynarmic64::SetWatchpointArray(const CpuDebugWatchpoint * watchpoints, uint32_t count)
{
    for (uint32_t i = 0, n = count < (uint32_t)m_watchpoints.size() ? count : (uint32_t)m_watchpoints.size(); i < n; i++)
    {
        m_watchpoints[i] = watchpoints[i];
    }
}

void ArmDynarmic64::SignalInterrupt(IKernelThread * /*thread*/)
{
    m_jit->HaltExecution(TranslateDynarmicHaltReason(CpuHaltReason::BreakLoop));
}

void ArmDynarmic64::ClearInstructionCache()
{
    DynarmicCallbacks64::InvalidateAllCodePageCaches();
    m_jit->ClearCache();
}

const void * ArmDynarmic64::InstructionCacheIdentity() const
{
#if defined(ARCHITECTURE_x86_64) || defined(_M_X64)
    return m_jit->GetSharedCacheIdentity();
#else
    return this;
#endif
}

CpuBackend ArmDynarmic64::GetBackend() const
{
    return CpuBackend::Dynarmic;
}

void ArmDynarmic64::InvalidateCacheRange(uint64_t addr, uint64_t size)
{
    DynarmicCallbacks64::InvalidateAllCodePageCaches();
    m_jit->InvalidateCacheRange(addr, size);
}

void ArmDynarmic64::Release()
{
    delete this;
}

#if defined(__linux__) && !defined(__ANDROID__)
ScopedJitExecution::ScopedJitExecution(IKernelProcess * /*process*/)
{
}

ScopedJitExecution::~ScopedJitExecution() = default;

void ScopedJitExecution::RegisterHandler()
{
}
#endif
