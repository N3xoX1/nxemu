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
#include "dynarmic/interface/A64/arch_features.h"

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

// Emitted calls use the Win64 register convention and shadow space on
// every x86-64 host. The entry trampoline itself uses the host C++ ABI.
#if defined(__x86_64__) && !defined(_WIN32)
#define NXEMU_AOT_CALLBACK __attribute__((ms_abi))
#else
#define NXEMU_AOT_CALLBACK
#endif

// Shared read-only tables referenced through AotGuestState (ASLR- and disk-cache-safe).
enum class AotHleMathIndex : uint32_t {
    Sinf = 0,
    Cosf = 1,
    Tanf = 2,
    Expf = 3,
    Logf = 4,
    Asinf = 5,
    Acosf = 6,
    Atanf = 7,
    Atan2f = 8,
    Powf = 9,
    Fmodf = 10,
    Sin = 11,
    Cos = 12,
    Tan = 13,
    Exp = 14,
    Log = 15,
    Asin = 16,
    Acos = 17,
    Atan = 18,
    Atan2 = 19,
    Pow = 20,
    Fmod = 21,
    Count = 22,
};

// Request to stop, in AotGuestState::halt, which is 0 otherwise. Compiled code compares it with the low half of
// the address of the guest memory, never that high: against a register, the compare and its branch are one operation.
constexpr uint32_t kAotHalt = ~uint32_t{0};

struct AotGuestState;
struct AotHleLz4Args {
    uint64_t src_va = 0;
    uint64_t dst_va = 0;
    int32_t src_size = 0;
    int32_t dst_cap = 0;
};

const uint32_t* AotCrc32IeeeTable() noexcept;
const void* const* AotHleMathTable() noexcept;
int64_t NXEMU_AOT_CALLBACK AotHleLz4DecompressSafe(AotGuestState* st, uint8_t* membase,
                                                   const AotHleLz4Args* args) noexcept;

// Guest state ABI shared with compiled x86-64 functions (r15 = AotGuestState*, r14 = fastmem base).
constexpr uint32_t kExclusiveSlots = 4;
constexpr uint32_t kExclusivePublished = 0x100;  // in excl_size: the reservation is in the slot of the core too
struct alignas(16) AotGuestState {
    uint64_t x[31]{};           // 0
    uint64_t sp = 0;            // 248
    uint64_t pc = 0;            // 256
    uint32_t nzcv = 0;          // 264 (ARM layout: N=31, Z=30, C=29, V=28; see kHostFlags for compiled code)
    uint32_t exit = 0;          // 268 (AotExitReason)
    const void* fast_table = nullptr; // 272 (indirect dispatch buckets)
    uint64_t (NXEMU_AOT_CALLBACK *fast_svc)(AotGuestState*, uint32_t) noexcept = nullptr; // 280
    uint64_t write_track_map = 0;  // 288
    void (NXEMU_AOT_CALLBACK *mark_page)(AotGuestState*, uint64_t) = nullptr; // 296
    uint64_t excl_addr = ~uint64_t{0};  // 304
    uint64_t excl_value = 0;    // 312
    uint64_t tpidrro = 0;       // 320
    uint64_t tpidr = 0;         // 328
    uint64_t (NXEMU_AOT_CALLBACK *nan_fixup)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = nullptr; // 336
    uint32_t wt_l2_offset = 0;  // 344
    uint32_t wt_l1_offset = 0;  // 348
    alignas(16) uint64_t v[32][2]{};  // 352
    uint32_t fpcr = 0;
    uint32_t fpsr = 0;
    uint32_t halt = 0;          // 872 (set by another thread: kAotHalt stops at the next preempt check)
    uint32_t svc_number = 0;
    uint64_t mem_fallback = 0;  // 880 (Fault::MemFallbackFn, called by the fault handler)
    uint64_t mem_ctx = 0;       // 888 (IMemory* or host context for mem_fallback)
    uint32_t chain_left = 0;
    uint32_t excl_size = 0;     // 900 (bytes of active LDXR reservation: 1/2/4/8/16, plus kExclusivePublished)
    uint64_t svc_ctx = 0;
    uint32_t core_index = 0;
    uint32_t pad_tail = 0;
    uint64_t wt_pages = ~uint64_t{0};  // 920 (valid L0 page count in write_track_map)
    const uint32_t* crc32_ieee_table = AotCrc32IeeeTable();  // 928 (4 x 256 slice-by-4 IEEE 802.3 table)
    const void* const* hle_math_table = AotHleMathTable();   // 936 (AotHleMathIndex function pointers)
    int64_t (NXEMU_AOT_CALLBACK *hle_lz4_decompress)(AotGuestState*, uint8_t*, const AotHleLz4Args*) noexcept =
        &AotHleLz4DecompressSafe;                            // 944 (LZ4_decompress_safe host fast-path)
    // One bit per guest page that faults until the GPU data in flight reaches guest memory. Only a
    // hint: a page that changes after the test still faults. No page when the map is absent.
    const uint64_t* held_page_bits = nullptr;                // 952
    uint64_t held_page_count = 0;                            // 960
    const void* checked_access = nullptr;                    // 968 (redoes the access at its return address)
    uint64_t check_save[2]{};                                // 976
    const uint64_t* held_write_bits = nullptr;               // 992 (pages that only writes fault on too)
    uint64_t excl_value_hi = 0;                              // 1000 (high half of a 16-byte LDXP reservation)
    uint32_t cache_op = 0;                                   // 1008 (IC operation + 1 for the host, 0 = none)
    uint32_t host_mxcsr = 0;                                 // 1012 (host MXCSR, saved by the entry trampoline)
    uint64_t cache_op_value = 0;                             // 1016
    // The addresses reserved by each core, shared with Dynarmic: a store by another core ends a reservation
    uint64_t* excl_slots = nullptr;                          // 1024 (kExclusiveSlots of them)
    uint64_t* excl_own = nullptr;                            // 1032 (the one of this core)
    volatile int* excl_lock = nullptr;                       // 1040 (1 = held)
};
// Compiled code may leave NZCV as the host flags, which cost one cycle to save instead of five:
// AL = SETO, plus kHostCarry when the host carry is the ARM one (add, logic) and not a borrow; AH = LAHF,
// whose bit 1 is always set and tells this form from the ARM one. Execute() returns the ARM layout.
// After a float compare AL is kHostFloat: ZF, PF and CF say equal, unordered (all three) and less.
constexpr uint32_t kHostFlags = 0x200, kHostCarry = 2, kHostFloat = 4;
constexpr uint32_t ArmFlags(uint32_t nzcv) {
    if (!(nzcv & kHostFlags)) return nzcv;
    if (nzcv & kHostFloat) return nzcv & 0x400 ? 0x30000000 : nzcv & 0x4000 ? 0x60000000 : nzcv & 0x100 ? 0x80000000 : 0x20000000;
    const uint32_t c = ((nzcv >> 8) ^ (nzcv & kHostCarry ? 0 : 1)) & 1;
    return (nzcv & 0xC000) << 16 | c << 29 | (nzcv & 1) << 28;
}
// RET, RETAA or RETAB. Pointers are never signed (see RETA in the translator).
constexpr bool IsReturn(uint32_t word) {
    return word == 0xD65F03C0u || (word | 0x400u) == 0xD65F0FFFu;
}
static_assert(offsetof(AotGuestState, svc_number) == 876);
static_assert(offsetof(AotGuestState, fpsr) == 868);
static_assert(offsetof(AotGuestState, excl_value_hi) == 1000);
static_assert(offsetof(AotGuestState, host_mxcsr) == 1012);
static_assert(offsetof(AotGuestState, excl_slots) == 1024);

// The reservations of a thread that runs without other cores
void UsePrivateReservations(AotGuestState& st);
static_assert(offsetof(AotGuestState, fast_table) == 272);
static_assert(offsetof(AotGuestState, chain_left) == 896);
static_assert(offsetof(AotGuestState, excl_size) == 900);
static_assert(offsetof(AotGuestState, wt_pages) == 920);
static_assert(offsetof(AotGuestState, crc32_ieee_table) == 928);
static_assert(offsetof(AotGuestState, hle_math_table) == 936);
static_assert(offsetof(AotGuestState, hle_lz4_decompress) == 944);
static_assert(offsetof(AotGuestState, fast_svc) == 280);
static_assert(offsetof(AotGuestState, mark_page) == 296);
static_assert(offsetof(AotGuestState, sp) == 248);
static_assert(offsetof(AotGuestState, excl_addr) == 304);
static_assert(offsetof(AotGuestState, excl_value) == 312);
static_assert(offsetof(AotGuestState, nan_fixup) == 336);
static_assert(offsetof(AotGuestState, v) == 352);
static_assert(offsetof(AotGuestState, halt) == 872);
static_assert(offsetof(AotGuestState, mem_fallback) == 880);
static_assert(offsetof(AotGuestState, mem_ctx) == 888);

// Does an unmasked invalid operation reach our handler, which gives the ARM result? Tried once per process
bool FloatTrapsWork();

struct GuestCpuFeatures
{
    Dynarmic::A64::ArchFeature arch_features = Dynarmic::A64::all_arch_features;
    uint8_t virtual_address_bits = 48;

    uint32_t ToCacheId() const { return static_cast<uint32_t>(arch_features) << 8 | virtual_address_bits; }
};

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
    bool preempt_check = false; // Cooperative `halt` check at entry & loop headers
    bool learn_targets = false; // Indirect calls remember what they reach, for the next start
    bool fastmem_traps = false; // Fault table per load/store (no code), used by the fault handler
    bool float_traps = false;   // The processor reports invalid operations (aot_float_trap.h): no test in the code
    GuestCpuFeatures guest;

    static AotCompilerOptions Strict() { return AotCompilerOptions{}; }
    // Native HLE may clobber AAPCS caller-saved state and approximate libm.
    // CpuInterface selects write tracking from the page table.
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

    // What the emulator runs, and so what the tests must run. The caller sets hw_write_track and
    // fast_nan, which depend on the page table and the user's settings.
    static AotCompilerOptions Production(bool recomp = false) {
        AotCompilerOptions o = recomp ? Recomp() : Strict();
        o.inline_leaves = true;
        o.group_leaves = true;
        o.group_imports = true;
        o.call_liveness = true;
        o.preempt_check = true;
        o.local_branch = true;
        o.join_suffixes = true;
        o.resume_entries = true;
        o.run_until_exit = true;
        o.fastmem_traps = true;
        o.learn_targets = true;
        o.float_traps = FloatTrapsWork();
        return o;
    }

    uint32_t ToIrOptionFlags() const {
        uint32_t f = IrOptFmaFusion;
        if (fast_nan) f |= IrOptFastNan;
        if (hw_write_track) f |= IrOptHwWriteTrack;
        if (aapcs_abi) f |= IrOptAapcsAbi;
        if (hle_mem) f |= IrOptHleMem;
        if (compact_regions) f |= IrOptCompactRegions;
        if (inline_leaves) f |= IrOptInlineLeaves;
        if (integer_regions) f |= IrOptIntegerRegions;
        if (preempt_check && resume_entries && !aapcs_abi) f |= IrOptResumeEntries;
        if (join_suffixes && !aapcs_abi) f |= IrOptJoinSuffixes;
        if (preempt_check && !aapcs_abi) {
            if (local_branch) f |= IrOptLocalBranch;
            if (group_imports && fastmem_traps && run_until_exit) f |= IrOptGroupImports;
            if (group_leaves && fastmem_traps) f |= IrOptGroupLeaves;
            if (pin_x8) f |= IrOptPinX8;
            if (call_liveness) f |= IrOptCallLiveness;
            if (learn_targets && group_leaves && fastmem_traps) f |= IrOptLearnTargets;
        }
        if (preempt_check) f |= IrOptPreemptCheck;
        if (preempt_check && run_until_exit) f |= IrOptRunUntilExit;
        if (fastmem_traps) f |= IrOptFastmemTrap;
        if (FloatTraps()) f |= IrOptFloatTraps;
        return f;
    }

    bool FloatTraps() const { return float_traps && fastmem_traps && !fast_nan; }

    AbiId ToAbiId() const { return aapcs_abi ? AbiId::OwnRecompAapcs : AbiId::OwnStrict; }

    // Bump when the generated code, AotGuestState or a callback changes: older caches are dropped.
    static constexpr uint32_t kCodegenVersion = 104;  // return address of a copy, clock recognition

    AotCacheConfig ToCacheConfig() const {
        AotCacheConfig config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, kCodegenVersion, ToAbiId(), ToIrOptionFlags());
        config.ir_options |= IrOptShareRegions;
        config.guest_cpu = guest.ToCacheId();
        return config;
    }
};

class AotCompiler {
public:
    explicit AotCompiler(AotCompilerOptions opts = AotCompilerOptions::Strict());


    // Compiles a single guest function starting at `job.guest_pc` into an `AotEntry`.
    // Thread-safe: each call uses its own scratch buffer and compiler state.
    bool CompileFunction(const HotFunctionJob& job, const CodeReader& read, const StartPredicate& is_start,
                         uint32_t fpcr, AotEntry& out_entry, std::string* out_error = nullptr,
                         const CodeBlockReader& read_block = {}) const;

    // Convenience adapter returning a CompileCallback ready for AotBackgroundTier.
    CompileCallback MakeCompileCallback(CodeReader read, StartPredicate is_start, uint32_t fpcr = 0,
                                        CodeBlockReader read_block = {}) const;

    // ARM NaN payload fixup helper called from cold paths in strict mode.
    static uint64_t NXEMU_AOT_CALLBACK NanFixup(uint64_t a, uint64_t b, uint64_t c, uint64_t r, uint64_t info);

    // GPU write-tracking helper called from cold paths when a page's dirty byte is 0.
    static void NXEMU_AOT_CALLBACK MarkWriteTrackPage(AotGuestState* st, uint64_t page);

    // Memory callback of the fault handler (Fault::MemFallbackFn). Returns 0 on success.
    static uint32_t MemFallback(AotGuestState* st, uint64_t vaddr, uint64_t info, uint64_t* buf);

    // Installs the x86-64 host -> AOT execution trampoline into `tier`.
    static bool InstallTrampoline(AotBackgroundTier& tier);

    // Executes a compiled AOT host entry with full runtime wiring (dispatch, write-track, NaN fixup).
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
