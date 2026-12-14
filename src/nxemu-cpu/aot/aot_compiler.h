// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T7.2 (C2.2): Production A64 -> x86-64 SSA function-tier compiler interface.
// Feeds Dynarmic's A64 IR frontend through our function-wide CFG/SSA optimizer
// and own x86-64 backend, emitting AotEntry records for AotBackgroundTier & T7.1 disk cache.
#pragma once

#include "aot_cache_format.h"
#include "aot_profiler.h"
#include "aot_runtime.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace Dynarmic::A64 {
class Jit;
}

namespace NxCpu::Aot {

using CodeReader = std::function<std::optional<uint32_t>(uint64_t)>;
using StartPredicate = std::function<bool(uint64_t)>;

enum AotExitReason : uint32_t {
    AotExitNone = 0,
    AotExitSvc = 1,
    AotExitReturnMismatch = 2,
    AotExitIndirect = 3,
    AotExitUnsupported = 4,
    AotExitPreempt = 5,
    AotExitDataAbort = 6,
    AotExitFpcr = 7,
};

// Guest state ABI shared with compiled x86-64 functions (r15 = AotGuestState*, r14 = fastmem base).
struct alignas(16) AotGuestState {
    uint64_t x[31]{};           // 0
    uint64_t sp = 0;            // 248
    uint64_t pc = 0;            // 256
    uint32_t nzcv = 0;          // 264 (ARM layout: N=31, Z=30, C=29, V=28)
    uint32_t exit = 0;          // 268 (AotExitReason)
    uint64_t slots = 0;         // 272 (uint64_t* host entry per call slot)
    uint64_t lookup = 0;        // 280 (void* (*)(AotGuestState*, uint64_t pc))
    uint64_t write_track_map = 0;  // 288
    uint64_t mark_page = 0;     // 296
    uint64_t excl_addr = ~uint64_t{0};  // 304
    uint64_t excl_value = 0;    // 312
    uint64_t tpidrro = 0;       // 320
    uint64_t tpidr = 0;         // 328
    uint64_t nan_fixup = 0;     // 336
    uint32_t wt_l2_offset = 0;  // 344
    uint32_t wt_l1_offset = 0;  // 348
    alignas(16) uint64_t v[32][2]{};  // 352
    uint32_t fpcr = 0;
    uint32_t fpsr = 0;
    uint32_t halt = 0;          // 872 (set by another thread: non-zero stops at the next preempt check)
    uint32_t svc_number = 0;
    uint64_t mem_fallback = 0;  // 880 (Fault::MemFallbackFn, called by the fault handler)
    uint64_t mem_ctx = 0;       // 888 (IMemory* or host context for mem_fallback)
    const void* fast_table = nullptr;
    uint32_t chain_left = 0;
    uint32_t pad_chain = 0;
    const uint32_t* flat_disp = nullptr;  // 912 (4-byte arena-relative offset per guest instruction)
    uint64_t flat_lo = 0;                 // 920
    uint64_t flat_span = 0;               // 928
    uint64_t arena_base = 0;              // 936
    uint64_t fast_svc = 0;                // 944 (uint64_t (*)(AotGuestState*, uint32_t svc_num))
    uint64_t svc_ctx = 0;                 // 952
    uint32_t core_index = 0;              // 960
    uint32_t pad_tail = 0;                // 964
};
static_assert(offsetof(AotGuestState, svc_number) == 876);
static_assert(offsetof(AotGuestState, fpsr) == 868);
static_assert(offsetof(AotGuestState, fast_table) == 896);
static_assert(offsetof(AotGuestState, chain_left) == 904);
static_assert(offsetof(AotGuestState, flat_disp) == 912);
static_assert(offsetof(AotGuestState, flat_lo) == 920);
static_assert(offsetof(AotGuestState, flat_span) == 928);
static_assert(offsetof(AotGuestState, arena_base) == 936);
static_assert(offsetof(AotGuestState, fast_svc) == 944);
static_assert(offsetof(AotGuestState, svc_ctx) == 952);
static_assert(offsetof(AotGuestState, core_index) == 960);
static_assert(offsetof(AotGuestState, sp) == 248);
static_assert(offsetof(AotGuestState, slots) == 272);
static_assert(offsetof(AotGuestState, excl_addr) == 304);
static_assert(offsetof(AotGuestState, excl_value) == 312);
static_assert(offsetof(AotGuestState, nan_fixup) == 336);
static_assert(offsetof(AotGuestState, v) == 352);
static_assert(offsetof(AotGuestState, halt) == 872);
static_assert(offsetof(AotGuestState, mem_fallback) == 880);
static_assert(offsetof(AotGuestState, mem_ctx) == 888);

struct AotCompilerOptions {
    bool hw_write_track = false;
    bool fast_nan = false;
    bool aapcs_abi = false;
    bool hle_mem = false;
    bool resume_entries = false;
    bool join_suffixes = false;
    bool pin_x8 = false;
    bool call_liveness = false;
    bool run_until_exit = false; // Requires preemption polls at entries, backedges and indirect transfers
    bool aggressive_alloc = true;
    bool integer_regions = false;
    bool group_imports = false;
    bool local_branch = false;
    bool group_leaves = false;
    bool inline_leaves = false;
    bool compact_regions = false;
    bool verified_abi = false;  // AbiScan facts: skip writing registers no reader can see (exact)
    bool preempt_check = false; // Cooperative `halt` check at entry & loop headers
    bool fastmem_traps = false; // Fault table per load/store (no code), used by the fault handler

    static AotCompilerOptions Strict() { return AotCompilerOptions{}; }
    // Native memcpy uses the AAPCS caller-clobbered convention. Overlapping copies
    // keep the guest implementation. CpuInterface selects tracking from the page table.
    static AotCompilerOptions Recomp() {
        AotCompilerOptions o;
        o.hw_write_track = true;
        o.hle_mem = true;
        return o;
    }
    static AotCompilerOptions RecompUnsafe() {
        AotCompilerOptions o = Recomp();
        o.fast_nan = true;
        o.aapcs_abi = true;
        o.aggressive_alloc = true;
        return o;
    }

    uint32_t ToIrOptionFlags() const {
        uint32_t f = IrOptFmaFusion;
        if (fast_nan) f |= IrOptFastNan;
        if (hw_write_track) f |= IrOptHwWriteTrack;
        if (aapcs_abi) f |= IrOptAapcsAbi;
        if (hle_mem) f |= IrOptHleMem;
        if (verified_abi) f |= IrOptVerifiedAbi;
        if (compact_regions) f |= IrOptCompactRegions;
        if (inline_leaves) f |= IrOptInlineLeaves;
        if (integer_regions) f |= IrOptIntegerRegions;
        if (preempt_check && resume_entries && !aapcs_abi && !verified_abi) f |= IrOptResumeEntries;
        if (join_suffixes && !aapcs_abi && !verified_abi) f |= IrOptJoinSuffixes;
        if (preempt_check && !aapcs_abi && !verified_abi) {
            if (local_branch) f |= IrOptLocalBranch;
            if (group_imports && fastmem_traps && run_until_exit) f |= IrOptGroupImports;
            if (group_leaves && fastmem_traps) f |= IrOptGroupLeaves;
            if (pin_x8) f |= IrOptPinX8;
            if (call_liveness) f |= IrOptCallLiveness;
        }
        if (preempt_check) f |= IrOptPreemptCheck;
        if (preempt_check && run_until_exit) f |= IrOptRunUntilExit;
        if (fastmem_traps) f |= IrOptFastmemTrap;
        return f;
    }

    AbiId ToAbiId() const { return aapcs_abi ? AbiId::OwnRecompAapcs : AbiId::OwnStrict; }
};

class AotCompiler {
public:
    explicit AotCompiler(AotCompilerOptions opts = AotCompilerOptions::Strict());

    // Verified ABI facts per module (AbiScan), shared by the compile workers
    struct AbiFactsCache;

    // Compiles a single guest function starting at `job.guest_pc` into an `AotEntry`.
    // Thread-safe: each call uses its own scratch buffer and compiler state. `abi`: needed for
    // the verified_abi option (without it the function keeps every register at its exits).
    bool CompileFunction(const HotFunctionJob& job, const CodeReader& read, const StartPredicate& is_start,
                         uint32_t fpcr, AotEntry& out_entry, std::string* out_error = nullptr,
                         AbiFactsCache* abi = nullptr, const CodeBlockReader& read_block = {}) const;

    // Convenience adapter returning a CompileCallback ready for AotBackgroundTier.
    CompileCallback MakeCompileCallback(CodeReader read, StartPredicate is_start, uint32_t fpcr = 0,
                                        CodeBlockReader read_block = {}) const;

    // ARM NaN payload fixup helper called from cold paths in strict mode.
    static uint64_t NanFixup(uint64_t a, uint64_t b, uint64_t c, uint64_t r, uint64_t info);

    // GPU write-tracking helper called from cold paths when a page's dirty byte is 0.
    static void MarkWriteTrackPage(AotGuestState* st, uint64_t page);

    // Memory callback of the fault handler (Fault::MemFallbackFn). Returns 0 on success.
    static uint32_t MemFallback(AotGuestState* st, uint64_t vaddr, uint64_t info, uint64_t* buf);

    // Installs the x86-64 host -> AOT execution trampoline into `tier`.
    static bool InstallTrampoline(AotBackgroundTier& tier);

    // Executes a compiled AOT host entry with full runtime wiring (slots, lookup, write-track, NaN fixup).
    // A tier compiled with IrOptRunUntilExit uses the halt flag instead of max_chain.
    static uint64_t Execute(AotBackgroundTier& tier, AotGuestState& st, uint8_t* membase, const uint8_t* host_entry,
                            uint32_t max_chain = 1);

    // State transfer between Dynarmic Tier-0 and AOT Tier-1.
    static void SyncFromDynarmic(Dynarmic::A64::Jit& jit, uint64_t tpidrro, AotGuestState& st);
    static void SyncToDynarmic(const AotGuestState& st, Dynarmic::A64::Jit& jit);

private:
    AotCompilerOptions m_opts;
};

}  // namespace NxCpu::Aot
