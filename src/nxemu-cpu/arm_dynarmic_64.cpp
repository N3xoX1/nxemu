// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstddef>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <module_common/log.h>
#include <mutex>
#include <cstring>
#include "cpu_model.h"
#include "cpu_settings.h"
#include "recompiler_log.h"
#include <array>
#include <atomic>
#include <limits>
#include <unordered_set>
#include "common/scope_exit.h"
#include <cstdint>
#include "arm_dynarmic.h"
#include "arm_dynarmic_64.h"
#include "host_float_mode.h"
#if defined(_M_X64) || defined(__x86_64__)
#include "aot/aot_compiler.h"
#include "aot/aot_runtime.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#endif
#include "dynarmic/interface/exclusive_monitor.h"
#include <common/maths.h>
#include <yuzu_common/page_table.h>
#include "common/literals.h"
#include "common/asserts.h"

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
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read8(vaddr);
    }
    uint16_t MemoryRead16(uint64_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read16(vaddr);
    }
    uint32_t MemoryRead32(uint64_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Read))
        {
            return 0;
        }
        return m_memory.Read32(vaddr);
    }
    uint64_t MemoryRead64(uint64_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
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
    void OnBlockCompiled(uint64_t start_pc, const std::string & block_log) override
    {
        RecompilerLog::Write(m_parent.m_coreIndex, m_process.IsApplication(), start_pc, block_log);
    }
    std::optional<uint32_t> MemoryReadCode(uint64_t vaddr) override
    {
        if (!m_memory.IsValidVirtualAddressRange(vaddr, sizeof(uint32_t)))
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

        return m_cached_code_page[(vaddr & CODE_PAGE_MASK) / sizeof(uint32_t)];
    }

    void InstructionSynchronizationBarrierRaised() override
    {
        InvalidateCodePageCache();
    }
    Vector MemoryRead128(uint64_t vaddr) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (m_check_memory_access && !CheckMemoryAccess(vaddr, 16, CpuDebugWatchpointType::Read))
        {
            return {};
        }
        return {m_memory.Read64(vaddr), m_memory.Read64(vaddr + 8)};
    }

    void MemoryWrite8(uint64_t vaddr, uint8_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Write))
        {
            m_memory.Write8(vaddr, value);
        }
    }

    void MemoryWrite16(uint64_t vaddr, uint16_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Write))
        {
            m_memory.Write16(vaddr, value);
        }
    }

    void MemoryWrite32(uint64_t vaddr, uint32_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Write))
        {
            m_memory.Write32(vaddr, value);
        }
    }
    void MemoryWrite64(uint64_t vaddr, uint64_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Write))
        {
            m_memory.Write64(vaddr, value);
        }
    }
    void MemoryWrite128(uint64_t vaddr, Vector value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        if (!m_check_memory_access || CheckMemoryAccess(vaddr, 16, CpuDebugWatchpointType::Write))
        {
            m_memory.Write64(vaddr, value[0]);
            m_memory.Write64(vaddr + 8, value[1]);
        }
    }

    bool MemoryWriteExclusive8(uint64_t vaddr, std::uint8_t value, std::uint8_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 1, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive8(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(uint64_t vaddr, std::uint16_t value, std::uint16_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 2, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive16(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(uint64_t vaddr, std::uint32_t value, std::uint32_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 4, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive32(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(uint64_t vaddr, std::uint64_t value, std::uint64_t expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 8, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive64(vaddr, value, expected);
    }
    bool MemoryWriteExclusive128(uint64_t vaddr, Vector value, Vector expected) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        return CheckMemoryAccess(vaddr, 16, CpuDebugWatchpointType::Write) && m_memory.WriteExclusive128(vaddr, value[1], value[0], expected[1], expected[0]);
    }

    void InterpreterFallback(uint64_t /*pc*/, std::size_t /*num_instructions*/) override
    {
        g_notify->BreakPoint(__FILE__, __LINE__);
    }

    void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, uint64_t value) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        InvalidateCodePageCache();
        switch (op)
        {
        case Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU:
        {
            static constexpr uint64_t ICACHE_LINE_SIZE = 64;

            const uint64_t cache_line_start = value & ~(ICACHE_LINE_SIZE - 1);
            m_parent.InvalidateCacheRange(cache_line_start, ICACHE_LINE_SIZE);
            break;
        }
        case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoU:
            m_parent.ClearInstructionCache();
            break;
        case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoUInnerSharable:
        default:
            LOG_DEBUG(Core_ARM, "Unprocessed instruction cache operation: {}", op);
            break;
        }

        m_parent.m_jit->HaltExecution(CpuHaltReason::CacheInvalidation);
    }

    void ExceptionRaised(uint64_t pc, Dynarmic::A64::Exception exception) override
    {
        const HostFloatMode float_mode(m_parent.m_host_mxcsr);
        switch (exception)
        {
        case Dynarmic::A64::Exception::WaitForInterrupt:
        case Dynarmic::A64::Exception::WaitForEvent:
        case Dynarmic::A64::Exception::SendEvent:
        case Dynarmic::A64::Exception::SendEventLocal:
        case Dynarmic::A64::Exception::Yield:
            return;
#if defined(_M_X64) || defined(__x86_64__)
        case Dynarmic::A64::Exception::ExternalEntry:
            // Stub block: the AOT tier has this function. RunThread goes back to it.
            m_parent.m_jit->HaltExecution(ArmDynarmic64::kAotEntryHalt);
            return;
#endif
        case Dynarmic::A64::Exception::NoExecuteFault:
            LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#018x}", pc);
#if defined(_M_X64) || defined(__x86_64__)
            m_parent.LogHandovers("prefetch abort");
#endif
            ReturnException(pc, CpuHaltReason::PrefetchAbort);
            return;
        default:
            if (m_debugger_enabled)
            {
                g_notify->BreakPoint(__FILE__, __LINE__);
            }
            else
            {
                // The guest goes on after the instruction and can come back to it every frame:
                // the symbols of every module are only worth reading once for each place.
                if (m_traced_exceptions.insert(pc).second)
                {
                    m_process.LogBacktrace(m_parent);
                }
                LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:#018x}, code = {:#010x})", static_cast<std::size_t>(exception), pc, m_memory.Read32(pc));
#if defined(_M_X64) || defined(__x86_64__)
                m_parent.LogHandovers("exception");
#endif
            }
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    bool IsExternalEntry(uint64_t pc, uint32_t fpcr) override
    {
        return m_parent.AotEligible(fpcr) && m_parent.m_aot_tier->HasEntryOrResume(pc);
    }
#endif

    void CallSVC(uint32_t svc) override
    {
        m_parent.m_svc = svc;
        m_parent.m_jit->HaltExecution(CpuHaltReason::SupervisorCall);
    }

    void AddTicks(uint64_t ticks) override
    {
        ASSERT_MSG(!m_parent.m_uses_wall_clock, "Dynarmic ticking disabled");

        uint64_t amortized_ticks = ticks / m_parent.m_coreCount;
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
        // Only integer math: games read the clock too often to switch the float mode each time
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
            m_parent.m_jit->HaltExecution(CpuHaltReason::DataAbort);
            return false;
        }
        if (!m_debugger_enabled)
        {
            return true;
        }
        UNIMPLEMENTED();
        return true;
    }

    void ReturnException(uint64_t pc, CpuHaltReason reason)
    {
        m_parent.GetContext(m_parent.m_breakpoint_context);
        m_parent.m_breakpoint_context.pc = pc;
        m_parent.m_jit->HaltExecution(reason);
    }

    static constexpr uint64_t CODE_PAGE_SIZE = 0x1000;
    static constexpr uint64_t CODE_PAGE_MASK = CODE_PAGE_SIZE - 1;
    static constexpr uint64_t INVALID_CODE_PAGE = std::numeric_limits<uint64_t>::max();

    static inline std::atomic<uint64_t> s_code_epoch{0};

    std::array<uint32_t, CODE_PAGE_SIZE / sizeof(uint32_t)> m_cached_code_page{};
    uint64_t m_last_code_page = INVALID_CODE_PAGE;
    uint64_t m_code_epoch = 0;

    ArmDynarmic64 & m_parent;
    IMemory & m_memory;
    ICoreSystem & m_system;
    IKernelProcess & m_process;
    uint64_t m_tpidrro_el0{};
    uint64_t m_tpidr_el0{};
    const bool m_debugger_enabled{};
    std::unordered_set<uint64_t> m_traced_exceptions;
    const bool m_check_memory_access{};
};

ArmDynarmic64::ArmDynarmic64(ICoreSystem & system, bool uses_wall_clock, IKernelProcess & process, Dynarmic::ExclusiveMonitor & monitor, uint32_t core_index, uint32_t core_count) :
    m_jit(nullptr),
    m_cb(std::make_unique<DynarmicCallbacks64>(*this, system, process)),
    m_uses_wall_clock(uses_wall_clock),
    m_system(system),
    m_monitor(monitor),
    m_svc(0),
    m_process(process),
    m_coreIndex(core_index),
    m_coreCount(core_count)
{
    // Compilation and CPU-run boundaries keep device deadlines in guest time,
    // independently of the optional HLE service CPU-cost accounting.
    m_track_guest_clock = m_uses_wall_clock;
    m_jit = MakeJit(process);
#if defined(_M_X64) || defined(__x86_64__)
    m_aot_state = std::make_unique<NxCpu::Aot::AotGuestState>();
#endif
    ScopedJitExecution::RegisterHandler();
}

ArmDynarmic64::~ArmDynarmic64()
{
    // Stop shared AOT compilation workers before process memory/page table teardown.
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_tier)
    {
        m_aot_tier->Shutdown();
    }
#endif
    // The shared code cache may still use the callbacks until the jit is detached
    m_jit.reset();
}

std::shared_ptr<Dynarmic::A64::Jit> ArmDynarmic64::MakeJit(IKernelProcess & process)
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
    config.host_mxcsr = &m_host_mxcsr;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = CounterFrequency;
    config.arch_features = ArchFeaturesOf(cpuSettings.cpu_model);
    config.virtual_address_bits = static_cast<std::uint8_t>(page_table.GetAddressSpaceWidth());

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

#if defined(_M_X64) || defined(__x86_64__)
    // Only use the AOT tier when the active CPU configuration matches its fastmem
    // and exclusive-store assumptions (64-bit fastmem, ignored memory aborts, and
    // per-core exclusives). Accurate, Paranoid, debug, and strict memory-abort
    // configurations remain on Dynarmic.
    m_aot_config_compatible = !cpuSettings.cpu_debug_mode &&
                              !m_cb->m_check_memory_access &&
                              config.fastmem_address_space_bits == 64 &&
                              config.HasOptimization(Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor);
#endif

    return std::make_shared<Dynarmic::A64::Jit>(config);
}

void ArmDynarmic64::Initialize()
{
}

ProcessorArchitecture ArmDynarmic64::GetArchitecture() const
{
    return ProcessorArchitecture::AArch64;
}

#if defined(_M_X64) || defined(__x86_64__)
static uint64_t NXEMU_AOT_CALLBACK ReadAotClock(NxCpu::Aot::AotGuestState* state, uint32_t num) noexcept
{
    // Only integer math, as above
    return num == 0x1E ? reinterpret_cast<ICoreTiming*>(state->svc_ctx)->GetClockTicks() : 0;
}
#endif

CpuHaltReason ArmDynarmic64::RunThread(IKernelThread * thread)
{
    ScopedJitExecution sj(thread->GetOwnerProcess());
    m_host_mxcsr = HostFloatMode::Current();

    m_jit->ClearExclusiveState();
    // The AOT halt flag is not cleared here: an interrupt signaled before this run must stop it.
    // It is cleared where the interrupt is consumed, like Dynarmic's own halt flag.
#if defined(_M_X64) || defined(__x86_64__)
    static const char* const stats_path = std::getenv("NXEMU_AOT_STATS");
    using Clock = std::chrono::steady_clock;
    static const char* const exits_path = std::getenv("NXEMU_AOT_EXITS");
    const bool trace = ((stats_path && *stats_path) || (exits_path && *exits_path)) && m_aot_tier;
    const bool trace_exits = trace && exits_path && *exits_path;
    unsigned reason = 9;
    uint64_t resume_pc = 0;
    bool matches_lr = false;
    double aot_seconds = 0;
    Clock::time_point jit_start{};
    const Clock::time_point start = trace ? Clock::now() : Clock::time_point{};
    SCOPE_EXIT {
        if (trace) {
            const Clock::time_point end = Clock::now();
            RunStats& counters = m_run_stats;
            counters.total += std::chrono::duration<double>(end - start).count();
            ++counters.runs;
            if (trace_exits) {
                ExitCost& row = counters.exits.at(reason)[resume_pc];
                ++row.count;
                row.lr_matches += matches_lr;
                row.aot_seconds += aot_seconds;
                if (jit_start != Clock::time_point{}) {
                    ++row.jit_runs;
                    row.jit_seconds += std::chrono::duration<double>(end - jit_start).count();
                }
            }
            const double now = std::chrono::duration<double>(end.time_since_epoch()).count();
            if (now - counters.last >= 1.0) {
                counters.last = now;
                const NxCpu::Aot::BackgroundTierStats stats = m_aot_tier->GetStats();
                static std::mutex log_mutex;
                std::lock_guard lock(log_mutex);
                if (trace_exits) {
                    if (std::FILE* file = std::fopen(exits_path, "a")) {
                        // Interval deltas, per core. Include zero-PC exits.
                        for (unsigned r = 0; r < counters.exits.size(); ++r) {
                            for (const auto& [pc, cost] : counters.exits[r]) {
                                std::fprintf(file, "%.6f,%u,%u,0x%llx,%llu,%llu,%llu,%.9f,%.9f\n",
                                    now, m_coreIndex, r, (unsigned long long)pc,
                                    (unsigned long long)cost.count, (unsigned long long)cost.jit_runs,
                                    (unsigned long long)cost.lr_matches, cost.aot_seconds, cost.jit_seconds);
                            }
                        }
                        std::fclose(file);
                    }
                    for (std::unordered_map<uint64_t, ExitCost>& rows : counters.exits) rows.clear();
                }
                if (std::FILE* file = stats_path && *stats_path ? std::fopen(stats_path, "a") : nullptr) {
                    std::fprintf(file, "%.6f,%u,%.9f,%.9f,%llu,%llu,%llu,%llu,%llu,%zu,%zu,%llu,%u,%u,%llu,%zu,%zu,%llu,%llu,%llu,%llu,%llu,%zu,%llu\n",
                        now, m_coreIndex, counters.total, counters.aot,
                        (unsigned long long)counters.runs, (unsigned long long)counters.hits,
                        (unsigned long long)stats.compiled_ok, (unsigned long long)stats.compiled_fail,
                        (unsigned long long)stats.loaded_from_disk, stats.dispatch_entries,
                        stats.pending_jobs, (unsigned long long)stats.compile_us,
                        m_aot_state_owner ? m_aot_state->fpcr : m_jit->GetFpcr(),
                        unsigned(m_uses_wall_clock), 0ULL,
                        size_t(stats.profiler.functions_tracked), stats.arena_used_bytes,
                        (unsigned long long)counters.native_entries,
                        (unsigned long long)counters.budget_hits, (unsigned long long)counters.indirect_hits,
                        (unsigned long long)counters.mismatch_hits, (unsigned long long)counters.return_hits,
                        stats.recipe_pending, (unsigned long long)stats.compiled_from_recipe);
                    std::fclose(file);
                }
            }
        }
    };
    // Set when Dynarmic stopped on a stub block of an AOT function (see IsExternalEntry)
    bool from_stub = false;
    RecordHandover(Handover::RunThread, m_aot_state_owner ? m_aot_state->pc : m_jit->GetPC(),
                   m_aot_state_owner ? m_aot_state->x[30] : m_jit->GetRegister(30), reinterpret_cast<uint64_t>(thread), 0);
aot_entry:
    const uint32_t cur_fpcr = m_aot_state_owner ? m_aot_state->fpcr : m_jit->GetFpcr();
    if (AotEligible(cur_fpcr))
    {
        uint8_t * membase = m_cached_fastmem;
        if (membase == nullptr) [[unlikely]]
        {
            membase = m_process.GetPageTable().FastmemArena();
            m_cached_fastmem = membase;
        }
        if (membase != nullptr)
        {
            uint64_t initial_pc = m_aot_state_owner ? m_aot_state->pc : m_jit->GetPC();
            reason = from_stub ? 10 : 8;
            resume_pc = initial_pc;
            const uint8_t * entry = m_aot_tier->Lookup(initial_pc);
            bool take_ret = false;
            if (entry == nullptr)
            {
                const uint64_t cur_gen = m_aot_tier->Generation();
                bool cached_ret = false;
                if (m_ret_pc_gen == cur_gen)
                {
                    for (uint64_t cached_pc : m_ret_pc_cache)
                    {
                        if (cached_pc == initial_pc)
                        {
                            cached_ret = true;
                            break;
                        }
                    }
                }
                else
                {
                    m_ret_pc_cache.fill(kNoRetPc);
                    m_ret_pc_gen = cur_gen;
                }
                if (!cached_ret)
                {
                    entry = m_aot_tier->LookupOrProfile(initial_pc, false);
                    // A blocking SVC wrapper resumes on its RET. Cache that instruction only
                    // on the core thread. Cross-thread invalidation advances the generation.
                    if (!entry && NxCpu::Aot::IsReturn(m_process.GetMemory().Read32(initial_pc)))
                    {
                        m_ret_pc_cache[m_ret_pc_next++ & (kRetPcCacheSize - 1)] = initial_pc;
                        cached_ret = true;
                    }
                }
                if (cached_ret)
                {
                    const uint64_t lr = m_aot_state_owner ? m_aot_state->x[30] : m_jit->GetRegister(30);
                    entry = m_aot_tier->LookupOrProfile(lr, false);
                    take_ret = entry != nullptr;
                    if (take_ret)
                    {
                        initial_pc = lr;
                    }
                }
            }
            if (entry != nullptr)
            {
                const bool entered_from_stub = from_stub;
                from_stub = false;
                // Sync overwrites the architectural state. Preserve the asynchronous halt.
                NxCpu::Aot::AotGuestState & st = *m_aot_state;
                if (!m_aot_static_init) [[unlikely]]
                {
                    static_assert(MaxCoreCount == NxCpu::Aot::kExclusiveSlots);
                    m_cached_excl_slots = Dynarmic::GetExclusiveMonitorAddressPointer(&m_monitor, 0);
                    m_cached_excl_own = m_cached_excl_slots + m_coreIndex;
                    m_cached_excl_lock = Dynarmic::GetExclusiveMonitorLockPointer(&m_monitor);
                    m_cached_wt_map = reinterpret_cast<uint64_t>(
                        m_process.GetPageTable().WriteTrackMap(m_cached_wt_l2, m_cached_wt_l1));
                    m_cached_mem_ctx = reinterpret_cast<uint64_t>(&m_process.GetMemory());
                    m_cached_svc_ctx = reinterpret_cast<uint64_t>(&m_system.Timing());
                    m_aot_static_init = true;
                }
                st.excl_addr = ~uint64_t{0};
                st.excl_slots = m_cached_excl_slots;
                st.excl_own = m_cached_excl_own;
                st.excl_lock = m_cached_excl_lock;
                // Written only when needed: the four slots share a cache line
                if (std::atomic_ref<uint64_t> slot(*st.excl_own); slot.load(std::memory_order_relaxed) != ~uint64_t{0})
                {
                    slot.store(~uint64_t{0}, std::memory_order_relaxed);
                }
                if (!m_aot_state_owner)
                {
                    m_aot_pstate_low = m_jit->GetPstate() & ~0xF0000000u;
                    NxCpu::Aot::AotCompiler::SyncFromDynarmic(*m_jit, m_cb->m_tpidrro_el0, st);
                    st.tpidr = m_cb->m_tpidr_el0;
                    m_aot_state_owner = true;
                }
                else
                {
                    st.tpidrro = m_cb->m_tpidrro_el0;
                    st.exit = NxCpu::Aot::AotExitNone;
                }
                if (take_ret)
                {
                    st.pc = initial_pc;
                }
                RecordHandover(Handover::AotEnter, st.pc, st.x[30], (entered_from_stub ? 1u : 0u) | (take_ret ? 2u : 0u), 0);
                st.write_track_map = m_cached_wt_map;
                st.wt_l2_offset = m_cached_wt_l2;
                st.wt_l1_offset = m_cached_wt_l1;
                st.wt_pages = m_cached_wt_l2;
                st.mem_ctx = m_cached_mem_ctx;
                {
                    // The GPU may publish its map between the two reads: a count without its map would
                    // send compiled code to a null bitmap. Both maps or neither, each within its own size.
                    IMemory& mem = m_process.GetMemory();
                    uint64_t read_pages = 0, write_pages = 0;
                    const uint64_t * read_bits = mem.GpuHeldPages(false, read_pages);
                    const uint64_t * write_bits = mem.GpuHeldPages(true, write_pages);
                    const bool both = read_bits != nullptr && write_bits != nullptr;
                    st.held_page_bits = both ? read_bits : nullptr;
                    st.held_write_bits = both ? write_bits : nullptr;
                    st.held_page_count = both ? std::min(read_pages, write_pages) : 0;
                }
                st.core_index = m_coreIndex;
                st.svc_ctx = m_cached_svc_ctx;
                st.fast_svc = &ReadAotClock;
                {
                    if (m_track_guest_clock) m_system.Timing().BeginCpuRun(m_coreIndex);
                    SCOPE_EXIT {
                        if (m_track_guest_clock) m_system.Timing().EndCpuRun(m_coreIndex);
                    };
                    while (entry != nullptr)
                    {
                        if (trace) ++m_run_stats.native_entries;
                        uint64_t next_pc = NxCpu::Aot::AotCompiler::Execute(*m_aot_tier, st, membase, entry, 64);
                        RecordHandover(Handover::AotExit, st.pc, st.x[30], next_pc, st.exit);
                        if (st.exit == NxCpu::Aot::AotExitIndirect || st.exit == NxCpu::Aot::AotExitReturnMismatch)
                        {
                            next_pc = st.pc;
                        }
                        else if (st.exit != NxCpu::Aot::AotExitNone || next_pc == 0)
                        {
                            break;
                        }
                        st.pc = next_pc;
                        if ((st.fpcr & ~0x01000000u) != 0) break;
                        if (std::atomic_ref<uint32_t>(st.halt).load(std::memory_order_acquire) != 0)
                        {
                            st.exit = NxCpu::Aot::AotExitPreempt;
                            break;
                        }
                        entry = m_aot_tier->Lookup(next_pc);
                        if (entry == nullptr)
                        {
                            entry = m_aot_tier->LookupOrProfile(next_pc, true);
                        }
                        // Only count transfers which immediately re-enter native code.
                        // A missing guest PC instead hands the remainder to Dynarmic.
                        if (trace && entry) {
                            if (st.exit == NxCpu::Aot::AotExitReturnMismatch) ++m_run_stats.mismatch_hits;
                            else if (!st.chain_left || (st.exit == NxCpu::Aot::AotExitIndirect && st.chain_left == 1))
                                ++m_run_stats.budget_hits;
                            else if (st.exit == NxCpu::Aot::AotExitIndirect) ++m_run_stats.indirect_hits;
                            else ++m_run_stats.return_hits;
                        }
                    }
                }
                if (st.cache_op != 0)
                {
                    const Dynarmic::A64::InstructionCacheOperation op = static_cast<Dynarmic::A64::InstructionCacheOperation>(st.cache_op - 1);
                    st.cache_op = 0;
                    m_cb->InstructionCacheOperationRaised(op, st.cache_op_value);
                }
                if (trace) {
                    ++m_run_stats.hits;
                    aot_seconds = std::chrono::duration<double>(Clock::now() - start).count();
                    m_run_stats.aot += aot_seconds;
                    reason = st.exit;
                    resume_pc = st.pc;
                    matches_lr = st.pc == st.x[30];
                }
                if (st.exit == NxCpu::Aot::AotExitPreempt)
                {
                    // Consumed here: also drop Dynarmic's copy, or its next Run stops at once
                    std::atomic_ref<uint32_t>(st.halt).store(0, std::memory_order_relaxed);
                    m_jit->ClearHalt(CpuHaltReason::BreakLoop);
                    return CpuHaltReason::BreakLoop;
                }
                if (st.exit == NxCpu::Aot::AotExitDataAbort)
                {
                    LogHandovers("data abort");
                    return CpuHaltReason::DataAbort;
                }
                if (st.exit == NxCpu::Aot::AotExitSvc)
                {
                    m_svc = st.svc_number;
                    return CpuHaltReason::SupervisorCall;
                }
                if (st.exit == NxCpu::Aot::AotExitUnsupported)
                {
                    (void)m_aot_tier->LookupOrProfile(st.pc, true);
                }
            }
        }
    }
    EnsureJitOwnsState();
    // At an AOT entry the Dynarmic block may be a stub, which would send the core straight back
    // here: the AOT code could not run (FPCR, removed function, or it exited at once with an
    // unsupported operation). A single step runs the real first instruction, then Dynarmic goes on.
    // Step always reports StepThread: drop it, or the core leaves here after one instruction and the
    // next RunThread clears the exclusive monitor between a LDXR at the entry and its STXR.
    if (from_stub || (m_aot_tier && m_aot_tier->Lookup(m_jit->GetPC()) != nullptr))
    {
        from_stub = false;
        RecordHandover(Handover::JitStep, m_jit->GetPC(), m_jit->GetRegister(30), 0, 0);
        constexpr uint32_t kStepOnly = static_cast<uint32_t>(kAotEntryHalt) | static_cast<uint32_t>(CpuHaltReason::StepThread);
        const uint32_t step_result = static_cast<uint32_t>(m_jit->Step()) & ~kStepOnly;
        if (step_result != 0)
        {
            if ((step_result & static_cast<uint32_t>(CpuHaltReason::BreakLoop)) != 0)
            {
                // Consumed here, as after Run: a stale flag would stop the next AOT entry at once
                std::atomic_ref<uint32_t>(m_aot_state->halt).store(0, std::memory_order_relaxed);
            }
            return static_cast<CpuHaltReason>(step_result);
        }
    }
    if (trace_exits) {
        if (reason == 9) resume_pc = m_jit->GetPC();
        jit_start = Clock::now();
    }
    RecordHandover(Handover::JitRun, m_jit->GetPC(), m_jit->GetRegister(30), 0, 0);
#endif
    CpuHaltReason result = [&] {
        if (m_track_guest_clock) m_system.Timing().BeginCpuRun(m_coreIndex);
        SCOPE_EXIT {
            if (m_track_guest_clock) m_system.Timing().EndCpuRun(m_coreIndex);
        };
        return m_jit->Run();
    }();
#if defined(_M_X64) || defined(__x86_64__)
    RecordHandover(Handover::JitStop, m_jit->GetPC(), m_jit->GetRegister(30), 0, static_cast<uint32_t>(result));
    if ((static_cast<uint32_t>(result) & static_cast<uint32_t>(kAotEntryHalt)) != 0)
    {
        result = static_cast<CpuHaltReason>(static_cast<uint32_t>(result) & ~static_cast<uint32_t>(kAotEntryHalt));
        if (result == CpuHaltReason::None)
        {
            if (trace_exits)
            {
                ExitCost& row = m_run_stats.exits.at(reason)[resume_pc];
                ++row.jit_runs;
                row.jit_seconds += std::chrono::duration<double>(Clock::now() - jit_start).count();
                jit_start = {};
            }
            from_stub = true;
            goto aot_entry;
        }
    }
    if ((static_cast<uint32_t>(result) & static_cast<uint32_t>(CpuHaltReason::BreakLoop)) != 0)
    {
        std::atomic_ref<uint32_t>(m_aot_state->halt).store(0, std::memory_order_relaxed);
    }
#endif
    return result;
}


#if defined(_M_X64) || defined(__x86_64__)
void ArmDynarmic64::LogHandovers(const char * why) const
{
    static constexpr const char * kNames[] = {"?", "run-thread", "aot-enter", "aot-exit", "jit-step", "jit-run", "jit-stop"};
    LOG_CRITICAL(Core_ARM, "Core {} {}: last AOT/JIT hand-overs, oldest first", m_coreIndex, why);
    const uint32_t count = m_handover_next < kHandoverEvents ? m_handover_next : kHandoverEvents;
    for (uint32_t i = 0; i < count; ++i)
    {
        const HandoverEvent & event = m_handovers[(m_handover_next - count + i) % kHandoverEvents];
        const uint32_t kind = static_cast<uint32_t>(event.kind);
        LOG_CRITICAL(Core_ARM, "  {:<10} pc={:#018x} x30={:#018x} aux={:#018x} exit={:#x}",
                     kNames[kind < std::size(kNames) ? kind : 0], event.pc, event.x30, event.aux, event.exit);
    }
}

bool ArmDynarmic64::AotEligible(uint32_t fpcr) const
{
    return m_aot_tier && m_aot_config_compatible && m_aot_tier->HasTrampoline() && m_uses_wall_clock &&
           !m_system.DebuggerEnabled() && (fpcr & ~0x01000000u) == 0;
}
#endif

void ArmDynarmic64::EnsureJitOwnsState()
{
#if defined(_M_X64) || defined(__x86_64__)
    if (!m_aot_state_owner)
    {
        return;
    }
    NxCpu::Aot::AotCompiler::SyncToDynarmic(*m_aot_state, *m_jit);
    m_jit->SetPstate(m_aot_pstate_low | (m_aot_state->nzcv & 0xF0000000u));
    m_cb->m_tpidr_el0 = m_aot_state->tpidr;
    m_aot_state_owner = false;
#endif
}

CpuHaltReason ArmDynarmic64::StepThread(IKernelThread * thread)
{
    ScopedJitExecution sj(thread->GetOwnerProcess());
    m_host_mxcsr = HostFloatMode::Current();

    EnsureJitOwnsState();
    m_jit->ClearExclusiveState();
    CpuHaltReason result = [&] {
        if (m_track_guest_clock) m_system.Timing().BeginCpuRun(m_coreIndex);
        SCOPE_EXIT {
            if (m_track_guest_clock) m_system.Timing().EndCpuRun(m_coreIndex);
        };
        return m_jit->Step();
    }();
    return result;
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
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_state_owner)
    {
        std::memcpy(args, m_aot_state->x, sizeof(args));
        return;
    }
#endif
    Dynarmic::A64::Jit & j = *m_jit;
    for (size_t i = 0, n = sizeof(args) / sizeof(args[0]); i < n; i++)
    {
        args[i] = j.GetRegister(i);
    }
}

void ArmDynarmic64::SetSvcArguments(const uint64_t (&args)[8])
{
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_state_owner)
    {
        std::memcpy(m_aot_state->x, args, sizeof(args));
        return;
    }
#endif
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

void ArmDynarmic64::SetTpidrroEl0(uint64_t value)
{
    m_cb->m_tpidrro_el0 = value;
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_state)
    {
        m_aot_state->tpidrro = value;
    }
#endif
}

void ArmDynarmic64::GetContext(CpuThreadContext & ctx) const
{
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_state_owner)
    {
        const NxCpu::Aot::AotGuestState & st = *m_aot_state;
        std::memcpy(ctx.r, st.x, 29 * sizeof(uint64_t));
        ctx.fp = st.x[29];
        ctx.lr = st.x[30];
        ctx.sp = st.sp;
        ctx.pc = st.pc;
        ctx.pstate = m_aot_pstate_low | (st.nzcv & 0xF0000000u);
        std::memcpy(ctx.v, st.v, sizeof(ctx.v));
        ctx.fpcr = st.fpcr;
        ctx.fpsr = st.fpsr;
        ctx.tpidr = st.tpidr;
        return;
    }
#endif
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
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_tier && m_aot_tier->HasTrampoline() && m_uses_wall_clock && !m_system.DebuggerEnabled())
    {
        NxCpu::Aot::AotGuestState & st = *m_aot_state;
        std::memcpy(st.x, ctx.r, 29 * sizeof(uint64_t));
        st.x[29] = ctx.fp;
        st.x[30] = ctx.lr;
        st.sp = ctx.sp;
        st.pc = ctx.pc;
        st.nzcv = ctx.pstate & 0xF0000000u;
        m_aot_pstate_low = ctx.pstate & ~0xF0000000u;
        std::memcpy(st.v, ctx.v, sizeof(ctx.v));
        st.fpcr = ctx.fpcr;
        st.fpsr = ctx.fpsr;
        st.tpidr = ctx.tpidr;
        st.tpidrro = m_cb->m_tpidrro_el0;
        m_cb->m_tpidr_el0 = ctx.tpidr;
        m_aot_state_owner = true;
        return;
    }
    m_aot_state_owner = false;
#endif
    Dynarmic::A64::Jit& j = *m_jit;

    // TODO: this is inconvenient
    std::array<uint64_t, 31> gpr;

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
#if defined(_M_X64) || defined(__x86_64__)
    std::atomic_ref<uint32_t>(m_aot_state->halt).store(NxCpu::Aot::kAotHalt, std::memory_order_release);
#endif
    m_jit->HaltExecution(CpuHaltReason::BreakLoop);
}

#if defined(_M_X64) || defined(__x86_64__)
void ArmDynarmic64::SetAotTier(std::shared_ptr<NxCpu::Aot::AotBackgroundTier> tier)
{
    EnsureJitOwnsState();
    m_aot_tier = std::move(tier);
    m_ret_pc_cache.fill(kNoRetPc);
    m_ret_pc_gen = ~uint64_t{0};
}
#endif

void ArmDynarmic64::ClearInstructionCache()
{
    DynarmicCallbacks64::InvalidateAllCodePageCaches();
    m_jit->ClearCache();
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_tier)
    {
        m_aot_tier->ClearAll();
    }
#endif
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
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_tier)
    {
        m_aot_tier->InvalidateRange(addr, size);
    }
#endif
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
