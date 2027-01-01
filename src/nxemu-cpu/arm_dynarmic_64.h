// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <array>
#include <atomic>
#include <memory>
#include <unordered_map>
#include "dynarmic/interface/A64/a64.h"
#include "hardware_properties.h"
#include <nxemu-module-spec/cpu.h>

#if defined(_M_X64) || defined(__x86_64__)
namespace NxCpu::Aot {
class AotBackgroundTier;
struct AotGuestState;
}
#endif

class DynarmicCallbacks64;

class ArmDynarmic64 final :
    public ICpuCore
{
    friend class DynarmicCallbacks64;

public:
    ArmDynarmic64(ICoreSystem & system, bool uses_wall_clock, IKernelProcess & process, Dynarmic::ExclusiveMonitor & monitor, uint32_t core_index, uint32_t core_count);
    ~ArmDynarmic64();

    // ICpuCore
    void Initialize() override;
    ProcessorArchitecture GetArchitecture() const override;
    uint32_t GetSvcNumber() const override;
    void GetContext(CpuThreadContext & ctx) const override;
    void SetContext(const CpuThreadContext & ctx) override;
    void GetSvcArguments(uint64_t (&args)[8]) const override;
    void SetSvcArguments(const uint64_t (&args)[8]) override;
    void SetTpidrroEl0(uint64_t value) override;
    CpuHaltReason RunThread(IKernelThread * thread) override;
    CpuHaltReason StepThread(IKernelThread * thread) override;
    void LockThread(IKernelThread * thread) override;
    void UnlockThread(IKernelThread * thread) override;
    void ClearInstructionCache() override;
    void InvalidateCacheRange(uint64_t addr, uint64_t size) override;
    const void * InstructionCacheIdentity() const override;
    const CpuDebugWatchpoint * HaltedWatchpoint() const override;
    void RewindBreakpointInstruction() override;
    void SetWatchpointArray(const CpuDebugWatchpoint * watchpoints, uint32_t count) override;
    void SignalInterrupt(IKernelThread * thread) override;

    void Release() override;
    CpuBackend GetBackend() const override;

#if defined(_M_X64) || defined(__x86_64__)
    // Attach a shared process-wide AOT background tier (optional; null = pure Dynarmic).
    void SetAotTier(std::shared_ptr<NxCpu::Aot::AotBackgroundTier> tier);
    const std::shared_ptr<NxCpu::Aot::AotBackgroundTier>& GetAotTier() const { return m_aot_tier; }
#endif

private:
    ArmDynarmic64() = delete;
    ArmDynarmic64(const ArmDynarmic64 &) = delete;
    ArmDynarmic64 & operator=(const ArmDynarmic64 &) = delete;

    std::shared_ptr<Dynarmic::A64::Jit> MakeJit(IKernelProcess & process);
#if defined(_M_X64) || defined(__x86_64__)
    // Internal halt bit: Dynarmic reached a stub block of a compiled AOT function
    static constexpr CpuHaltReason kAotEntryHalt = static_cast<CpuHaltReason>(0x80000000u);
    bool AotEligible(uint32_t fpcr) const;

    // Flight recorder: the last hand-overs between the AOT tier and Dynarmic, written to the log
    // when the guest crashes, to tell where a bad PC came from. A few stores per hand-over.
    enum class Handover : uint8_t
    {
        RunThread = 1, // pc, aux = thread
        AotEnter,      // pc, aux = 1 from stub, 2 RET of an SVC wrapper
        AotExit,       // pc = state pc, aux = returned pc, exit = AOT exit
        JitStep,       // pc
        JitRun,        // pc
        JitStop,       // pc, exit = halt reason (low bits)
    };
    struct HandoverEvent
    {
        uint64_t pc;
        uint64_t x30;
        uint64_t aux;
        uint32_t exit;
        Handover kind;
    };
    static constexpr uint32_t kHandoverEvents = 32;
    void RecordHandover(Handover kind, uint64_t pc, uint64_t x30, uint64_t aux, uint32_t exit)
    {
        HandoverEvent & event = m_handovers[m_handover_next++ % kHandoverEvents];
        event.pc = pc;
        event.x30 = x30;
        event.aux = aux;
        event.exit = exit;
        event.kind = kind;
    }
    void LogHandovers(const char * why) const;
#endif
    void EnsureJitOwnsState();

    std::shared_ptr<Dynarmic::A64::Jit> m_jit{};
    std::unique_ptr<DynarmicCallbacks64> m_cb{};
#if defined(_M_X64) || defined(__x86_64__)
    std::shared_ptr<NxCpu::Aot::AotBackgroundTier> m_aot_tier{};
    // Lives as long as the core: SignalInterrupt sets its `halt` from another thread
    std::unique_ptr<NxCpu::Aot::AotGuestState> m_aot_state;
    // Lazy state ownership: avoids 880-byte SyncFrom/ToDynarmic copies across SVC and Preempt exits.
    bool m_aot_state_owner{false};
    bool m_aot_config_compatible{false};
    uint32_t m_aot_pstate_low{0};
    // Per-core cache of verified SVC-wrapper RET PCs: skips m_placed_mutex, profiler, and Read32
    // on the ~350k/sec SVC returns. Invalidated on code invalidation or AOT generation change.
    static constexpr size_t kRetPcCacheSize = 8;
    // No instruction has this address, unlike 0, which a wild branch can reach
    static constexpr uint64_t kNoRetPc = ~uint64_t{0};
    std::array<uint64_t, kRetPcCacheSize> m_ret_pc_cache{};
    uint64_t m_ret_pc_gen{~uint64_t{0}};
    uint32_t m_ret_pc_next{0};
    // Cached process-invariant AOT pointers (populated once on first AOT entry)
    uint8_t * m_cached_fastmem{nullptr};
    uint64_t m_cached_wt_map{0};
    uint32_t m_cached_wt_l2{0};
    uint32_t m_cached_wt_l1{0};
    uint64_t * m_cached_excl_slots{nullptr};
    uint64_t * m_cached_excl_own{nullptr};
    volatile int * m_cached_excl_lock{nullptr};
    uint64_t m_cached_mem_ctx{0};
    uint64_t m_cached_svc_ctx{0};
    bool m_aot_static_init{false};
    std::array<HandoverEvent, kHandoverEvents> m_handovers{};
    uint32_t m_handover_next{0};
#endif
    bool m_uses_wall_clock;

    // Watchpoint info
    const CpuDebugWatchpoint * m_halted_watchpoint{};
    CpuThreadContext m_breakpoint_context{};
    std::array<CpuDebugWatchpoint, WatchpointCount> m_watchpoints;
    ICoreSystem & m_system;
    Dynarmic::ExclusiveMonitor & m_monitor;
    uint32_t m_svc;
    // Host MXCSR when guest code started, for the emulator code it calls back
    uint32_t m_host_mxcsr{0};
    IKernelProcess & m_process;
    uint32_t m_coreIndex;
    uint32_t m_coreCount;
#if defined(_M_X64) || defined(__x86_64__)
    struct ExitCost {
        uint64_t count{}, jit_runs{}, lr_matches{};
        double aot_seconds{}, jit_seconds{};
    };
    struct RunStats {
        // Indexed by AotExitReason, then by the PC where execution resumes.
        // 8 = initial dispatch miss, 9 = ineligible run.
        // 10 = back to AOT from a Dynarmic stub block that had no entry after all.
        std::array<std::unordered_map<uint64_t, ExitCost>, 11> exits;
        double last = 0, total = 0, aot = 0;
        uint64_t runs = 0, hits = 0, native_entries = 0;
        uint64_t budget_hits = 0, indirect_hits = 0, mismatch_hits = 0, return_hits = 0;
    } m_run_stats;
#endif
    bool m_track_guest_clock{};
};
