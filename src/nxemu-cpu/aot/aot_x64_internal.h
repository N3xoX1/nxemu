// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Private internal declarations for the x86-64 AOT SSA backend (shared across
// aot_x64_pins.cpp, aot_x64_prepare.cpp, aot_x64_lower.cpp, and aot_x64_backend.cpp).
#pragma once

#if defined(_M_X64) || defined(__x86_64__)
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "aot_cache_format.h"
#include "aot_cfg.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>

#include "aot_ir_types.h"
#include "aot_fault_site.h"
#include "aot_fp_helpers.h"
#include "aot_ir_interp.h"
#include "dynarmic/ir/opcodes.h"

#if !defined(NDEBUG) || defined(NXEMU_AOT_CHECK_INVARIANTS)
#define NXEMU_AOT_INVARIANTS 1
inline void AotInvariantCheck(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "AOT compiler invariant violated: %s\n", msg);
        std::abort();
    }
}
#else
#define NXEMU_AOT_INVARIANTS 0
#endif

namespace NxCpu::Aot::Internal::X64 {

using namespace Xbyak;
using namespace Xbyak::util;
using Op = Dynarmic::IR::Opcode;
constexpr u16 O(Op o) {
    return static_cast<u16>(o);
}
using s8 = std::int8_t;
using s16 = std::int16_t;

// Guest register set: x0-30, 31 sp, 33.. q0-31
struct RegSet {
    u64 lo = 0, hi = 0;
    static RegSet Bit(int n) {
        RegSet r;
        if (n < 64) {
            r.lo = u64{1} << n;
        } else {
            r.hi = u64{1} << (n - 64);
        }
        return r;
    }
    bool Test(int n) const { return n < 64 ? (lo >> n & 1) != 0 : (hi >> (n - 64) & 1) != 0; }
    RegSet& operator|=(const RegSet& o) {
        lo |= o.lo;
        hi |= o.hi;
        return *this;
    }
    RegSet operator|(const RegSet& o) const {
        RegSet r = *this;
        r |= o;
        return r;
    }
    bool operator!=(const RegSet& o) const { return lo != o.lo || hi != o.hi; }
};

// IR type bits
constexpr u16 kU1 = 1 << 5, kU8 = 1 << 6, kU16 = 1 << 7, kU32 = 1 << 8, kU64 = 1 << 9, kU128 = 1 << 10, kNZCV = 1 << 12;

// GuestState offsets (spike.h)
constexpr int kStX = 0, kStSP = 248, kStPC = 256, kStNZCV = 264, kStExit = 268,
              kStWtMap = 288, kStExclAddr = 304, kStExclValue = 312, kStTpidrro = 320, kStTpidr = 328, kStNan = 336, kStV = 352,
              kStHalt = 872, kStMemFallback = 880, kStMemCtx = 888,
              kStFastSvc = offsetof(AotGuestState, fast_svc), kStCoreIndex = offsetof(AotGuestState, core_index),
              kStExclSize = offsetof(AotGuestState, excl_size), kStWtPages = offsetof(AotGuestState, wt_pages),
              kStCrc32Table = offsetof(AotGuestState, crc32_ieee_table),
              kStHeldBits = offsetof(AotGuestState, held_page_bits), kStHeldCount = offsetof(AotGuestState, held_page_count),
              kStHeldWriteBits = offsetof(AotGuestState, held_write_bits),
              kStCheckedAccess = offsetof(AotGuestState, checked_access),
              kStExclSlots = offsetof(AotGuestState, excl_slots), kStExclOwn = offsetof(AotGuestState, excl_own),
              kStExclLock = offsetof(AotGuestState, excl_lock), kStCheckSave = offsetof(AotGuestState, check_save),
              kStHleMath = offsetof(AotGuestState, hle_math_table),
              kStHleLz4 = offsetof(AotGuestState, hle_lz4_decompress);

// Then jb: asked to stop (kAotHalt), jae: go on. r14: guest memory
inline void CompareHalt(CodeGenerator& c) { c.cmp(r14d, dword[r15 + kStHalt]); }

enum class HleKind : u8 {
    None = 0,
    Memcpy,
    Memmove,
    Memset,
    Strlen,
    Strnlen,
    Strchr,
    Memchr,
    MemcmpU32,
    MemcmpS64,
    StrcmpU32,
    StrcmpS64,
    StrncmpU32,
    StrncmpS64,
    Crc32IeeeDataLen,
    Crc32IeeeInitDataLen,
    Crc32IeeeRawInitDataLen,
    Crc32IeeeDataLenInit,
    Crc32IeeeDataLenRawInit,
    Crc32cDataLen,
    Crc32cInitDataLen,
    Crc32cRawInitDataLen,
    Crc32cDataLenInit,
    Crc32cDataLenRawInit,
    MathSinf,
    MathCosf,
    MathTanf,
    MathExpf,
    MathLogf,
    MathAsinf,
    MathAcosf,
    MathAtanf,
    MathAtan2f,
    MathPowf,
    MathFmodf,
    MathSin,
    MathCos,
    MathTan,
    MathExp,
    MathLog,
    MathAsin,
    MathAcos,
    MathAtan,
    MathAtan2,
    MathPow,
    MathFmod,
    Lz4DecompressSafe,
    OsMutexLock,
    OsMutexUnlock,
    OsTicksToNs,
    OsTickSeconds,
};

// Frame offsets inside cold helper stubs (after `sub rsp, cold_sub`, rsp % 16 == 0)
constexpr int kArg5 = 32;       // 5th helper argument
constexpr int kGprSave = 48;    // volatile GPRs around cold helper calls: 7 x 8 (48..103)
constexpr int kXmmSave = 112;   // xmm0-5: 6 x 16 (112..207)
constexpr int kNanBuf = 208;    // 4 x 16 operands for the NaN helper (208..271)
constexpr int kScratch = 272;   // 8 bytes (272..279)
constexpr int kColdSubZero = 280;    // from rsp%16==8 (zero-frame leaf) -> rsp%16==0
constexpr int kColdSubFramed = 288;  // from rsp%16==0 (framed function) -> rsp%16==0
constexpr int kEvexSave = 280;       // xmm16-23: 8 x 16 (280..407), only with kEvexSaveSize more bytes
constexpr int kEvexSaveSize = 128;

// xmm16-23 can hold guest registers. They are volatile in the Windows and the System V ABI.
inline bool HostHasEvexXmm() {
    // Match the exact CPU and OS state requirements recorded in the disk cache.
    constexpr uint32_t required = IsaAvx512F | IsaAvx512VL | IsaAvx512DQ;
    static const bool has = (DetectHostIsaFlags() & required) == required;
    return has;
}

// 512-bit ZMM bulk loops without Intel-style turbo frequency downclocking (AMD Zen 4/5+).
inline bool HostHasFastAvx512Zmm() {
    static const bool has = [] {
        const Xbyak::util::Cpu cpu;
        return (DetectHostIsaFlags() & IsaAvx512F) && cpu.has(Xbyak::util::Cpu::tAMD);
    }();
    return has;
}

// Unified guest-to-host register ABI across all compiled guest functions:
//   r15 = GuestState*, r14 = membase (permanent across all guest calls).
//   Global pinned GPRs (never flushed/reloaded across guest calls):
//     X0=rbx(3), X1=rbp(5), X2=rsi(6), X3=rdi(7), SP(31)=r12(12), X30(LR)=r13(13), X19=r8(8).
//   Global pinned XMMs (Windows callee-saved xmm7..xmm15, never flushed/reloaded across calls):
//     Q0..Q3 = xmm12..xmm15, Q4..Q7 = xmm10..xmm7, Q8 = xmm11.
//   Free block-local/scratch registers: GPR rax,rcx,rdx,r9,r10,r11 (6); XMM xmm0..xmm6 (7).
constexpr int kVolatileGpr[7] = {0, 1, 2, 8, 9, 10, 11};  // Windows volatile GPRs (index 3 is r8 = X19)
constexpr int kFreeGpr[6] = {0, 1, 2, 9, 10, 11};         // rax rcx rdx r9 r10 r11
constexpr std::pair<int, int> kGlobalGprPins[] = {
    {0, 3}, {1, 5}, {2, 6}, {3, 7}, {31, 12}, {30, 13}, {19, 8},
};
constexpr std::pair<int, int> kGlobalXmmPins[] = {
    {0, 12}, {1, 13}, {2, 14}, {3, 15}, {4, 10}, {5, 9}, {6, 8}, {7, 7}, {8, 11},
};

constexpr u64 kNanVec = 1u << 16;
constexpr u64 kNanThree = 1u << 17;

enum CC { kO, kNO, kB, kAE, kE, kNE, kBE, kA, kS, kNS, kP, kNP, kL, kGE, kLE, kG, kAlways, kNever, kNone };

enum class Src : u8 { None, Sub, Add, Logic, FpCmp };

inline bool IsPseudo(u16 o) {
    return o == O(Op::GetNZCVFromOp) || o == O(Op::GetCarryFromOp) || o == O(Op::GetOverflowFromOp);
}

inline bool IsFpScalar(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::FPAdd32: case Op::FPAdd64: case Op::FPSub32: case Op::FPSub64: case Op::FPMul32: case Op::FPMul64:
    case Op::FPDiv32: case Op::FPDiv64: case Op::FPMulAdd32: case Op::FPMulAdd64: case Op::FPMulSub32: case Op::FPMulSub64:
        return true;
    default:
        return false;
    }
}

inline int GuestGprOf(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64GetW: case Op::A64GetX: case Op::A64SetW: case Op::A64SetX:
        return static_cast<int>(i.args[0].imm);
    case Op::A64GetSP: case Op::A64SetSP:
        return 31;
    default:
        return -1;
    }
}

inline int GuestQOf(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64GetS: case Op::A64GetD: case Op::A64GetQ: case Op::A64SetS: case Op::A64SetD: case Op::A64SetQ:
        return static_cast<int>(i.args[0].imm);
    default:
        return -1;
    }
}

inline bool IsGuestWrite(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64SetW: case Op::A64SetX: case Op::A64SetSP: case Op::A64SetS: case Op::A64SetD: case Op::A64SetQ:
        return true;
    default:
        return false;
    }
}

// What runs outside of the generated code, and may read the registers
inline bool MayStop(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64CallSupervisor: case Op::A64ExceptionRaised: case Op::A64DataCacheOperationRaised:
    case Op::A64InstructionCacheOperationRaised: case Op::A64InstructionSynchronizationBarrier:
        return true;
    default:
        return false;
    }
}

// Bit of the guest register an instruction writes (as the lifter)
inline RegSet WrittenBit(const InstRec& i) {
    const int g = GuestGprOf(i);
    if (g >= 0 && IsGuestWrite(i)) {
        return RegSet::Bit(g);
    }
    const int q = GuestQOf(i);
    if (q >= 0 && IsGuestWrite(i)) {
        return RegSet::Bit(33 + q);
    }
    return {};
}

struct Loc {
    s8 gpr = -1;
    s8 xmm = -1;
    s16 slot = -1;     // spill slot
    u8 xmm_lane = 0;   // 0 = low 64 bits, 1 = high 64 bits (paired XMM GPR)
    bool alias = false;  // the register is a pinned guest register (read only)
    bool defined = false;
};

class Emitter : public CodeGenerator {
public:
    Emitter(u8* buf, size_t size) : CodeGenerator(size, buf) {}
};

class OwnCompiler {
public:
    OwnCompiler(const FunctionIR& f, u8* buf, size_t size, AotCompilerOptions o = {}, bool host_entry_ = false,
                const CodeBlockReader* read_ro_ = nullptr, const AccessChecks* checks_ = nullptr,
                const CalleeSummaryLookup* summaries_ = nullptr)
        : fn(f), c(buf, size), opts(o), host_entry(host_entry_), buf_ptr(buf), read_ro(read_ro_), checks(checks_),
          summaries(summaries_) {}

    void SpareScratch() { spare_scratch = true; }
    static constexpr const char* kOutOfRegisters = "out of registers";
    std::string Run(size_t& entry_offset, size_t& code_size, u32& traps, u32& calls);
    size_t fast_entry_offset = 0;
    size_t hle_fast_entry_off = 0;
    HleKind hle_kind = HleKind::None;
    NxCpu::Aot::IrInterp::OsMutexInfo hle_os_mutex{};
    NxCpu::Aot::IrInterp::OsClockInfo hle_os_clock{};
    std::vector<AotResumeSite> resumes;
    AotCalleeSummary out_summary;
    std::vector<std::pair<uint64_t, AotCalleeSummary>> summary_deps;
    std::vector<uint64_t> missing_summary_callees;
    std::vector<RelocRec> TakeSlotRelocs() { return std::move(slot_relocs); }
    std::vector<NxCpu::Aot::Fault::Site> TakeTrapSites();

private:
    const FunctionIR& fn;
    Emitter c;
    AotCompilerOptions opts;
    bool spare_scratch = false;  // pin no host register an instruction could need as scratch
    bool host_entry;  // called from C++ (the test driver at 0x7f000000)
    u8* buf_ptr;
    const CodeBlockReader* read_ro = nullptr;
    const AccessChecks* checks = nullptr;
    const CalleeSummaryLookup* summaries = nullptr;
    std::unordered_map<u64, AotCalleeSummary> queried_summaries;
    uint16_t used_host_gpr_mask = 0x0007u;  // rax, rcx, rdx
    uint16_t used_host_xmm_mask = 0;
    bool used_cpp_call = false;

    const AotCalleeSummary* QueryCalleeSummary(u64 target) {
        if (!summaries || host_entry || target == fn.entry) return nullptr;
        std::unordered_map<u64, AotCalleeSummary>::iterator it = queried_summaries.find(target);
        if (it == queried_summaries.end()) {
            const AotCalleeSummary s = (*summaries)(target);
            it = queried_summaries.emplace(target, s).first;
            if (s.Valid()) {
                summary_deps.push_back({target, s});
            } else {
                missing_summary_callees.push_back(target);
            }
        }
        return it->second.Valid() ? &it->second : nullptr;
    }
    u32 access_id = 0;      // Fault::SiteId of the op being lowered, with kSiteChecked
    bool access_write = false;
    std::string error;

    // function wide
    int gpr_pin[32];         // guest gpr (31 = sp) -> host GPR, -1
    int gpr_xmm_pin[32];     // guest gpr (0..30) -> host XMM (pure 64-bit load/store bank), -1
    s8 gpr_xmm_lane[32];     // 0 = low 64 bits, 1 = high 64 bits
    s8 gpr_xmm_partner[32];  // partner guest GPR in the other 64-bit lane, or -1 if solo
    int q_pin[32];           // guest q -> host xmm, -1
    struct LocalGprPin {
        int guest = -1;
        int host = -1;
        int borrowed_global = -1;  // >= 0 if `host` normally holds this global pin
        bool written = false;
        bool skip_entry_load = false;
    };
    struct LocalQPin {
        int guest = -1;            // Q9..Q31
        int host = -1;             // host XMM (xmm6..4 or borrowed global xmm7..15)
        int borrowed_global = -1;  // >= 0 if `host` normally holds global Q0..Q8
        bool written = false;
        bool skip_entry_load = false;
    };
    struct XmmGprPin {
        int g_lo = -1;
        int g_hi = -1;  // >= 0 when paired (128-bit LDP/STP coalescing)
        int host_xmm = -1;
        bool written_lo = false;
        bool written_hi = false;
        bool skip_entry_lo = false;
        bool skip_entry_hi = false;
    };
    struct BorrowedScratchXmm {
        int host = -1;             // borrowed global host XMM (xmm7..15) added to AllocXmm scratch pool
        int borrowed_global = -1;  // global Q0..Q8 normally held in `host`
    };
    std::vector<LocalGprPin> local_gpr_pins;
    std::vector<LocalQPin> local_q_pins;
    std::vector<BorrowedScratchXmm> borrowed_scratch_xmms;
    std::vector<XmmGprPin> xmm_gpr_pins;
    struct PinRegion {
        int gpr_pin[32];
        int q_pin[32];
        s8 host_gpr_guest[16];
        s8 host_xmm_guest[16];
        u32 gpr_local_pin_mask = 0;
        u32 xmm_local_pin_mask = 0;
        bool has_local_pins = false;
    };
    std::vector<PinRegion> regions;      // regions[0] = function-wide base pin layout; 1..R = loop regions
    std::vector<int> block_region;       // per-block region index into `regions`
    int wt_map_reg = -1;
    int wt_map_borrowed_global = -1;
    u32 gpr_local_pin_mask = 0;  // host GPRs holding local pins (must save if volatile)
    u32 xmm_local_pin_mask = 0;  // host XMMs holding XMM-backed GPR or local Q pins
    std::vector<u32> must_def_out;
    std::vector<u32> may_def_in, may_def_out;
    std::vector<u32> gpr_live_in;
    std::vector<u32> q_must_def_out;
    std::vector<u32> q_may_def_in, q_may_def_out;
    std::vector<u32> q_live_in;
    std::vector<u32> q_zext32_in, q_zext64_in;  // bit q set -> Q[q] upper 96/64 bits proven zero at block entry
    std::vector<bool> is_loop_header;
    std::vector<bool> blk_reachable, blk_in_loop;
    std::vector<int> next_emitted_block;
    bool per_exit_flush = false;       // flush exact masks at exits instead of a common epilogue
    bool needs_entry_prologue = false; // true when any local pin needs entry load or borrow save
    size_t cur_bi = 0;
    std::vector<bool> flags_live_in;
    std::vector<bool> flags_read_in;  // an instruction of this function reads them: kept in the ARM layout
    std::vector<bool> flags_arm_in;   // written by this function on every path, so in the ARM layout if read
    bool flags_written = false;       // same, by the current block
    std::vector<Label> labels, after_poll;
    std::vector<bool> back_edge;  // [2 * block + successor]: closes a loop, so it is polled
    bool loop_poll_open = false;
    struct PollConstant {
        size_t begin = 0, end = 0;
        std::function<void()> emit;
    };
    std::vector<PollConstant> poll_constants;  // instructions of the poll with an address relative to RIP
    std::optional<Label> loop_poll_cold;  // current block: see LoopPollEdge
    size_t loop_poll_begin = 0, loop_poll_deferred = 0, loop_poll_traps = 0;
    std::deque<Label> edge_labels;
    std::vector<int> block_of_pc_index;
    Label fn_entry, fn_self_entry, epi, epi_raw, tail_epi;
    Label return_mismatch, indirect_miss;
    bool needs_indirect_miss = false;
    Label wt_mark_thunk, cold_save_thunk, cold_restore_thunk;
    Label const_fma_abs32, const_fma_min32, const_fma_abs64, const_fma_min64;
    Label const_fp_sign32, const_fp_sign64;
    Label const_fp_sabs32, const_fp_sabs64, const_fp_sneg32, const_fp_sneg64;
    Label const_est_min32, const_est_max32, const_est_exp32, const_est_rmax32;
    Label const_est_mask32, const_est_half32, const_est_bit15, const_est_one32;
    bool needs_fma_const32 = false, needs_fma_const64 = false;
    bool fma_fz0_used = false;  // FPCR==0 specialization for FMA NaN chaining (guarded by cmp [r15+fpcr], 0)
    bool needs_fp_sign32 = false, needs_fp_sign64 = false;
    bool needs_fp_sabs32 = false, needs_fp_sabs64 = false;
    bool needs_fp_sneg32 = false, needs_fp_sneg64 = false;
    std::map<u64, Label> float_constants;   // after the code; one load each
    std::map<u64, Label> scalar_constants;  // with zeros above, 16 bytes
    std::map<u64, Label> vector_constants;  // the same, for both halves of a vector
    bool needs_rsqrt_vec32 = false, needs_recip_vec32 = false;
    u32 wt_cold_count = 0, fp_cold_count = 0;
    bool has_calls = false;
    bool PinX8() const { return (opts.ToIrOptionFlags() & IrOptPinX8) != 0; }
    bool CallLiveness() const { return (opts.ToIrOptionFlags() & IrOptCallLiveness) != 0; }
    bool zero_frame = false;
    bool use_self_entry = false;
    int max_slots = 0;
    u32 trap_sites = 0;
    u32 checked_off = 0;    // last access behind a check
    u64 cur_block_pc = 0;
    u32 call_sites = 0;
    std::vector<RelocRec> slot_relocs;
    std::vector<NxCpu::Aot::Fault::Site> trap_records;
    std::vector<NxCpu::Aot::Fault::Site> float_records;
    static constexpr s32 kSlotDispPlaceholder = 0x12345678;
    void EmitTargetCell(u32 slot);
    void RecordSlotReloc(u32 slot, s32 addend = 0) {
        slot_relocs.push_back(RelocRec{static_cast<u32>(c.getSize() - 4), slot, addend});
    }
    std::vector<size_t> sub_rsp_patches;  // offsets of `sub rsp, imm32` in prologues
    std::vector<size_t> return_patches;   // offsets of `add rsp, imm32` in inline Return blocks
    std::vector<size_t> tail_patches;     // offsets of `jmp tail_epi` in TailCall blocks
    std::vector<std::function<void()>> deferred, jump_tables;  // emitted after the blocks, in this order

    // block local
    const BlockRec* blk = nullptr;
    u32 base = 0;  // first inst index
    std::vector<Loc> loc;
    std::vector<int> last;       // last use position, block relative
    std::vector<bool> xmm_class; // U32/U64 value kept in an XMM register
    std::vector<bool> needed;    // pseudo op values that must be computed
    std::vector<bool> live_after;  // SetNZCV: flags read later
    std::vector<bool> arm_flags;   // NZCV value (or SetNZCV) that an instruction of this function reads
    std::vector<bool> alias_ok;  // GetX/GetQ of a pinned register may alias it
    std::vector<s8> fused;       // flag consumer -> 1 when it uses the host flags of a re-emitted compare
    std::vector<s32> fuse_src;   // consumer -> op instruction (global index)
    // A NaN check for several operations, by the position of the last one (aot_x64_nan.cpp)
    struct NanCheck {
        std::vector<std::pair<u32, bool>> leaves;  // what to test, 64-bit elements. None: the operation there does
        std::vector<u32> members;                  // operations to do again
        std::vector<std::pair<u32, u32>> guest;    // members written to a guest Q register before the check, by which instruction
        std::vector<u32> dying;                    // values kept until here for the cold code
    };
    std::vector<bool> nan_covered;  // no check of its own
    std::map<u32, NanCheck> nan_checks;
    std::vector<std::vector<u32>> pseudo_of;  // op -> pseudo instructions to compute at the op
    struct AddrFold {
        u32 base_ref = ~0u;  // global index of base address value
        s32 disp = 0;        // signed byte displacement
    };
    struct LeaScaleFold {
        u32 base_ref = ~0u;
        u32 idx_ref = ~0u;
        u8 scale = 0;  // 2, 4, or 8
        s32 disp = 0;
    };
    std::vector<AddrFold> addr_fold;       // block-relative: Add64/Sub64 eligible for [r14+base+disp]
    std::vector<LeaScaleFold> lea_scale_fold;  // block-relative: Add(base, Lsl(idx, 1/2/3)) (+ disp32)
    std::vector<bool> addr_folded_only;    // block-relative: all uses are folded into memory ops
    std::vector<u8> zext_bits;             // block-relative: guaranteed zero-extended bit width (8/16/32/64)
    std::vector<bool> fp_swap;             // block-relative: scalar float operation with its operands in the other order
    std::vector<u8> xmm_zext_bits;         // block-relative: guaranteed zero-extended XMM bit width (32/64/128)
    std::vector<bool> skip_xmm_zext;       // block-relative: ZeroExtendLongToQuad/VectorZeroUpper whose upper bits are unused
    std::vector<bool> is_zero_vec;         // block-relative: vector constant 0 (materialized via vxorps on demand)
    std::vector<s8> inplace_pin;           // block-relative: Add/Sub directly updating pinned guest GPR (same src/dst), else -1
    std::vector<s8> lea_pin;               // block-relative: Add/Sub computing directly into pinned guest GPR via LEA, else -1
    std::vector<s8> direct_pin_gpr;        // block-relative: Get/ReadMemory loading directly into pinned guest GPR, else -1
    bool swap_args = false;                // SwapsOperands, for the instruction being lowered
    std::vector<s8> def_pin;               // block-relative: host register of a pinned guest GPR that DefGpr gives the result, else -1
    std::vector<s8> def_xpin;              // the same for DefXmm and a pinned guest Q register
    std::vector<s8> direct_pin_q;          // block-relative: ReadMemory128/FPVector writing directly into pinned guest Q, else -1
    std::vector<s8> mem64_to_xmm_gpr;      // block-relative: ReadMemory64 directly targeting solo gpr_xmm_pin[g], else -1
    struct LdpPair {
        s8 hx = -1;
        s32 k2 = -1;        // block-relative index of second ReadMemory64
        s32 disp1 = 0;
        u32 base_ref = ~0u;
    };
    struct StpPair {
        s8 hx = -1;
        s32 disp1 = 0;
        u32 base_ref = ~0u;
    };
    struct MemGprPair {
        s8 g_lo = -1;
        bool swap = false;
        s32 disp1 = 0;
        u32 base_ref = ~0u;
        s32 k2 = -1;
    };
    std::vector<LdpPair> ldp_pair;         // block-relative: 128-bit fused LDP pair
    std::vector<StpPair> stp_pair;         // block-relative: 128-bit fused STP pair (at second store)
    std::vector<MemGprPair> ldp_mem_pair;  // block-relative: 128-bit fused LDP pair for adjacent unpinned GPRs
    std::vector<MemGprPair> stp_mem_pair;  // block-relative: 128-bit fused STP pair for adjacent unpinned GPRs (at k2)
    std::vector<bool> skip_inst;           // block-relative: instruction skipped (fused into pair or sunk add)
    std::vector<s32> sunk_add_at_set;      // block-relative: at A64SetX/W/SP, global index of sunk Add/Sub
    std::vector<bool> skip_set;            // block-relative: A64SetX/W/SP folded into inplace_pin/lea_pin/mem64_to_xmm_gpr/ldp_pair
    struct VecElemFold {
        u32 vec_ref = ~0u;
        u8 src_lane = 0;
    };
    std::vector<VecElemFold> vec_elem_fold; // block-relative: VectorSetElement32 folding VectorGetElement32 (+Broadcast)
    std::vector<bool> skip_vec_op;          // block-relative: VectorGetElement32/VectorBroadcastElement32 folded into vinsertps
    std::vector<u8> get_q_clean;            // block-relative: A64GetS/D whose pinned Q already has upper 96/64 bits zero
    struct StoreLaneFold {
        u32 vec_ref = ~0u;
        u8 lane = 0;
    };
    std::vector<StoreLaneFold> store_lane_fold; // block-relative: A64WriteMemory8/16/32/64 folding VectorGetElement*
    struct FpMemFold {
        u32 load_ref = ~0u;
        s8 arg_idx = -1;
    };
    std::vector<FpMemFold> fp_mem_fold;    // block-relative: Fast-NaN FP op folding A64ReadMemory* directly
    std::vector<bool> realias_set;         // block-relative: A64SetX/W/SP/Q re-aliases its source value to the pinned host reg
    s32 checkbit_diff = -1;                // global index of the Sub32/Sub64 that IsZero tests: one compare
    s32 checkbit_fused = -1;               // global index of TestBit/IsZero fused into CheckBit terminal
    s8 checkbit_mem_gpr = -1;              // unpinned guest GPR folded into CheckBit memory test
    bool checkbit_mem_wide = false;
    u32 checkbit_src_ref = ~0u;            // unwrapped source ref for CheckBit when wrapper skipped
    std::vector<s8> cmp_mem_arg0;          // block-relative: unpinned guest GPR folded as arg0 of CMP (Sub)
    std::vector<s8> cmp_mem_arg1;          // block-relative: unpinned guest GPR folded as arg1 of CMP (Sub)
    std::vector<s8> rmw_mem_gpr;           // block-relative: 64-bit Add/Sub/And/Or/Eor(imm32) RMW on [r15+off]
    std::vector<s32> nzcv_src;             // block-relative, then the terminal: value with the ARM flags it reads, -1: the state
    std::vector<bool> test_only;           // block-relative: And(x, imm) read for its flags only, each reader tests x again
    std::vector<s8> alu_mem_rhs;           // block-relative: unpinned guest GPR folded as RHS [r15+off] of ALU op
    u64 page_base_val = 0;                 // shared 4KB constant page base for immediate loads/sets
    int page_base_first = -1, page_base_last = -1;
    int page_base_reg = -1;
    // A mask that later selects of the block use again: of which comparison, and all ones if which condition holds
    int mask_reg = -1, mask_last = -1;
    u32 mask_compare = 0, mask_cond = 0;
    bool mask_wide = false;
    bool sink_term_nzcv = false;           // sink terminal NZCV packing to Cond terminal / single live successor edge
    bool sink_live0 = false, sink_live1 = false;
    bool sink_arm0 = false, sink_arm1 = false;  // that successor's flags are read, not only exposed
    bool sink_jump_nzcv = false;           // sink NZCV packing across Jump back-edge into poll_only loop header
    s32 sink_jump_op = -1;                 // global index of flag-producing op for sink_jump_nzcv
    bool term_flags_live = false;          // Cond terminal's flags are already live in x86 RFLAGS from inplace_pin op
    int gpr_owner[16];
    int xmm_owner[16];
    u32 locked_gpr = 0, locked_xmm = 0;
    std::vector<int> free_slots;
    int slots_used = 0;
    RegSet mw;
    s32 fuse_term_src = -1;

    static constexpr int kScratchOwner = -2;
    static constexpr int kFree = -1;
    static constexpr int kPinned = -3;
    static constexpr int kMaskOwner = -5;
    static constexpr int kPageBaseOwner = -4;

    // ---- helpers -----------------------------------------------------------------------------------
    bool Fail(const std::string& e) {
        if (error.empty()) {
            error = e;
        }
        return false;
    }
    const InstRec& I(u32 g) const { return fn.insts[g]; }
    int Pos(u32 g) const { return static_cast<int>(g - base); }
    Loc& L(u32 g) { return loc[g - base]; }

    static Reg64 R(int i) { return Reg64(i); }
    static Xmm X(int i) { return Xmm(i); }

    static CodeGenerator::LabelType JType(const Label& l) {
        return l.getAddress() ? CodeGenerator::T_AUTO : CodeGenerator::T_NEAR;
    }

    void Jcc(CC cc, const Label& l) {
        const CodeGenerator::LabelType jt = JType(l);
        switch (cc) {
        case kO: c.jo(l, jt); break;
        case kNO: c.jno(l, jt); break;
        case kB: c.jb(l, jt); break;
        case kAE: c.jae(l, jt); break;
        case kE: c.je(l, jt); break;
        case kNE: c.jne(l, jt); break;
        case kBE: c.jbe(l, jt); break;
        case kA: c.ja(l, jt); break;
        case kS: c.js(l, jt); break;
        case kNS: c.jns(l, jt); break;
        case kP: c.jp(l, jt); break;
        case kNP: c.jnp(l, jt); break;
        case kL: c.jl(l, jt); break;
        case kGE: c.jge(l, jt); break;
        case kLE: c.jle(l, jt); break;
        case kG: c.jg(l, jt); break;
        case kAlways: c.jmp(l, jt); break;
        case kNever: break;
        }
    }
    void Cmov(CC cc, const Reg64& d, const Reg64& s) {
        switch (cc) {
        case kO: c.cmovo(d, s); break;
        case kNO: c.cmovno(d, s); break;
        case kB: c.cmovb(d, s); break;
        case kAE: c.cmovae(d, s); break;
        case kE: c.cmove(d, s); break;
        case kNE: c.cmovne(d, s); break;
        case kBE: c.cmovbe(d, s); break;
        case kA: c.cmova(d, s); break;
        case kS: c.cmovs(d, s); break;
        case kNS: c.cmovns(d, s); break;
        case kP: c.cmovp(d, s); break;
        case kNP: c.cmovnp(d, s); break;
        case kL: c.cmovl(d, s); break;
        case kGE: c.cmovge(d, s); break;
        case kLE: c.cmovle(d, s); break;
        case kG: c.cmovg(d, s); break;
        case kAlways: c.mov(d, s); break;
        case kNever: break;
        }
    }
    void Cmov32(CC cc, const Reg64& d, const Reg64& s) {
        const Reg32 d32 = d.cvt32();
        const Reg32 s32 = s.cvt32();
        switch (cc) {
        case kO: c.cmovo(d32, s32); break;
        case kNO: c.cmovno(d32, s32); break;
        case kB: c.cmovb(d32, s32); break;
        case kAE: c.cmovae(d32, s32); break;
        case kE: c.cmove(d32, s32); break;
        case kNE: c.cmovne(d32, s32); break;
        case kBE: c.cmovbe(d32, s32); break;
        case kA: c.cmova(d32, s32); break;
        case kS: c.cmovs(d32, s32); break;
        case kNS: c.cmovns(d32, s32); break;
        case kP: c.cmovp(d32, s32); break;
        case kNP: c.cmovnp(d32, s32); break;
        case kL: c.cmovl(d32, s32); break;
        case kGE: c.cmovge(d32, s32); break;
        case kLE: c.cmovle(d32, s32); break;
        case kG: c.cmovg(d32, s32); break;
        case kAlways: c.mov(d32, s32); break;
        case kNever: c.mov(d32, d32); break;  // CMOVcc clears the upper half in every case
        }
    }
    void Setcc(CC cc, const Reg8& d) {
        switch (cc) {
        case kO: c.seto(d); break;
        case kNO: c.setno(d); break;
        case kB: c.setb(d); break;
        case kAE: c.setae(d); break;
        case kE: c.sete(d); break;
        case kNE: c.setne(d); break;
        case kBE: c.setbe(d); break;
        case kA: c.seta(d); break;
        case kS: c.sets(d); break;
        case kNS: c.setns(d); break;
        case kP: c.setp(d); break;
        case kNP: c.setnp(d); break;
        case kL: c.setl(d); break;
        case kGE: c.setge(d); break;
        case kLE: c.setle(d); break;
        case kG: c.setg(d); break;
        case kAlways: c.mov(d, 1); break;
        case kNever: c.mov(d, 0); break;
        }
    }

    // ARM condition after a host compare of the flag source
    static bool FpCmpSwapped(u32 cond) {
        return cond == 2 || cond == 3 || cond == 4 || cond == 5 || cond == 8 || cond == 9;
    }
    static CC FusedCC(Src s, u32 cond) {
        static const CC sub[14] = {kE, kNE, kAE, kB, kS, kNS, kO, kNO, kA, kBE, kGE, kL, kG, kLE};
        static const CC add[14] = {kE, kNE, kB, kAE, kS, kNS, kO, kNO, kNone, kNone, kGE, kL, kG, kLE};
        static const CC logic[14] = {kE, kNE, kNever, kAlways, kS, kNS, kNever, kAlways, kNever, kAlways, kGE, kL, kG, kLE};
        // For FpCmp, conds {2,3,4,5,8,9} compare (b, a) via vucomiss/d; {6,7,10,11,12,13} compare (a, b).
        // eq and ne test a mask, and hold if it is not zero.
        static const CC fpcmp[14] = {kNE, kNE, kBE, kA, kA, kBE, kP, kNP, kB, kAE, kAE, kB, kA, kBE};
        if (cond >= 14) {
            return kAlways;
        }
        switch (s) {
        case Src::Sub: return sub[cond];
        case Src::Add: return add[cond];
        case Src::Logic: return logic[cond];
        case Src::FpCmp: return fpcmp[cond];
        default: return kNone;
        }
    }

    // ---- register allocation ----------------------------------------------------------------------
    bool Owned(int r, bool xmm) const { return (xmm ? xmm_owner[r] : gpr_owner[r]) >= 0; }

    int Spill(bool xmm) {
        if (xmm && mask_reg >= 0 && !(locked_xmm >> mask_reg & 1)) return DropMask();
        // victim: an owned, unlocked register whose value is used last
        int best = -1, best_last = -1;
        for (int r = 0; r < 16; ++r) {
            const int owner = xmm ? xmm_owner[r] : gpr_owner[r];
            if (owner < 0 || ((xmm ? locked_xmm : locked_gpr) >> r & 1)) {
                continue;
            }
            const int l = last[owner - base];
            if (l > best_last) {
                best_last = l;
                best = r;
            }
        }
        if (best < 0) {
            // page_base_reg holds a rematerializable 4KB page constant; drop it before failing.
            if (!xmm && page_base_reg >= 0 && !(locked_gpr & (1u << page_base_reg))) {
                const int r = page_base_reg;
                gpr_owner[r] = kFree;
                page_base_reg = -1;
                return r;
            }
            Fail(kOutOfRegisters);
            return xmm ? 0 : 0;
        }
        const u32 v = static_cast<u32>(xmm ? xmm_owner[best] : gpr_owner[best]);
        int slot;
        if (!free_slots.empty()) {
            slot = free_slots.back();
            free_slots.pop_back();
        } else {
            slot = slots_used++;
            max_slots = std::max(max_slots, slots_used);
        }
        if (xmm) {
            c.vmovups(ptr[rsp + 16 * slot], X(best));
            L(v).xmm = -1;
            xmm_owner[best] = kFree;
        } else {
            c.mov(qword[rsp + 16 * slot], R(best));
            L(v).gpr = -1;
            gpr_owner[best] = kFree;
        }
        L(v).slot = static_cast<s16>(slot);
        return best;
    }

    int internal_branch_depth = 0;
    struct ScopedInternalBranch {
        int& depth;
        explicit ScopedInternalBranch(int& d) : depth(d) { ++depth; }
        ~ScopedInternalBranch() { --depth; }
    };
#if NXEMU_AOT_INVARIANTS
    void VerifyBlockInvariants(size_t bi) const;
#endif

    // Every register the code writes to goes through here: callers keep values in the others (out_summary)
    void TakeGpr(int r, int owner) {
        gpr_owner[r] = owner;
        used_host_gpr_mask |= static_cast<uint16_t>(1u << r);
    }

    int AllocGpr(int owner) {
#if NXEMU_AOT_INVARIANTS
        AotInvariantCheck(internal_branch_depth == 0, "AllocGpr forbidden inside an unjoined internal branch");
#endif
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kFree) {
                TakeGpr(r, owner);
                locked_gpr |= 1u << r;
                return r;
            }
        }
        const int r = Spill(false);
        TakeGpr(r, owner);
        locked_gpr |= 1u << r;
        return r;
    }

    // Forgets the mask kept for the selects that follow (KeepMask)
    int DropMask() {
        const int r = mask_reg;
        if (r >= 0) xmm_owner[r] = kFree;
        mask_reg = -1;
        return r;
    }

    int AllocXmm(int owner) {
#if NXEMU_AOT_INVARIANTS
        AotInvariantCheck(internal_branch_depth == 0, "AllocXmm forbidden inside an unjoined internal branch");
#endif
        for (int r = 0; r < 16; ++r) {
            if (xmm_owner[r] == kFree) {
                xmm_owner[r] = owner;
                locked_xmm |= 1u << r;
                used_host_xmm_mask |= static_cast<uint16_t>(1u << r);
                return r;
            }
        }
        const int r = Spill(true);
        xmm_owner[r] = owner;
        locked_xmm |= 1u << r;
        used_host_xmm_mask |= static_cast<uint16_t>(1u << r);
        return r;
    }

    Reg64 ScratchGpr() { return R(AllocGpr(kScratchOwner)); }
    Xmm ScratchXmm() { return X(AllocXmm(kScratchOwner)); }
    void EvictGpr(int r) {
#if NXEMU_AOT_INVARIANTS
        AotInvariantCheck(internal_branch_depth == 0, "EvictGpr forbidden inside an unjoined internal branch");
#endif
        if (gpr_owner[r] == kPageBaseOwner) {
            for (int nr : kFreeGpr) {
                if (nr != r && gpr_owner[nr] == kFree && !(locked_gpr & (1u << nr))) {
                    c.mov(R(nr), R(r));
                    TakeGpr(nr, kPageBaseOwner);
                    gpr_owner[r] = kFree;
                    page_base_reg = nr;
                    return;
                }
            }
            gpr_owner[r] = kFree;
            page_base_reg = -1;
            return;
        }
        if (gpr_owner[r] < 0) return;
        const u32 v = static_cast<u32>(gpr_owner[r]);
        for (int nr : kFreeGpr) {
            if (nr != r && gpr_owner[nr] == kFree && !(locked_gpr & (1u << nr))) {
                c.mov(R(nr), R(r));
                TakeGpr(nr, static_cast<int>(v));
                gpr_owner[r] = kFree;
                L(v).gpr = static_cast<s8>(nr);
                return;
            }
        }
        int slot;
        if (!free_slots.empty()) {
            slot = free_slots.back();
            free_slots.pop_back();
        } else {
            slot = slots_used++;
            max_slots = std::max(max_slots, slots_used);
        }
        c.mov(qword[rsp + 16 * slot], R(r));
        L(v).gpr = -1;
        L(v).slot = static_cast<s16>(slot);
        gpr_owner[r] = kFree;
    }
    Reg64 GetPageBaseReg() {
        if (page_base_reg < 0) {
            const int r = AllocGpr(kPageBaseOwner);
            c.mov(R(r).cvt32(), static_cast<u32>(page_base_val));
            page_base_reg = r;
        } else {
            locked_gpr |= 1u << page_base_reg;
        }
        return R(page_base_reg);
    }
    void FreeScratch() {
        for (int r = 0; r < 16; ++r) {
            if (gpr_owner[r] == kScratchOwner) {
                gpr_owner[r] = kFree;
            }
            if (xmm_owner[r] == kScratchOwner) {
                xmm_owner[r] = kFree;
            }
        }
    }

    void FreeValue(u32 v) {
        Loc& l = L(v);
        if (!l.alias) {
            if (l.gpr >= 0 && gpr_owner[l.gpr] == static_cast<int>(v)) {
                gpr_owner[l.gpr] = kFree;
            }
            if (l.xmm >= 0 && xmm_owner[l.xmm] == static_cast<int>(v)) {
                xmm_owner[l.xmm] = kFree;
            }
        }
        if (l.slot >= 0) {
            free_slots.push_back(l.slot);
        }
        l = Loc{};
    }

    // Register of a value, reloading a spill. Locks it for the current instruction.
    Reg64 ValGpr(u32 v) {
        if (IsZeroVec(v)) {
            const Reg64 t = ScratchGpr();
            c.xor_(t.cvt32(), t.cvt32());
            return t;
        }
        Loc& l = L(v);
        if (!l.defined) {
            Fail("use of an undefined value");
            return rax;
        }
        if (l.gpr >= 0) {
            locked_gpr |= 1u << l.gpr;
            return R(l.gpr);
        }
        if (l.xmm >= 0) {  // an XMM class value read as an integer
            const Reg64 t = ScratchGpr();
            if (l.xmm_lane == 1) {
                c.vpextrq(t, X(l.xmm), 1);
            } else {
                c.vmovq(t, X(l.xmm));
            }
            return t;
        }
        const int r = AllocGpr(static_cast<int>(v));
        if (xmm_class[v - base]) {
            c.mov(R(r), qword[rsp + 16 * l.slot]);
            gpr_owner[r] = kScratchOwner;  // a copy, the value stays spilled
            return R(r);
        }
        c.mov(R(r), qword[rsp + 16 * l.slot]);
        free_slots.push_back(l.slot);
        l.slot = -1;
        l.gpr = static_cast<s8>(r);
        return R(r);
    }

    bool IsZeroVec(u32 v) const {
        return v >= base && v < base + is_zero_vec.size() && is_zero_vec[v - base];
    }

    // Whether a pinned register holds a guest register in each half.
    bool HoldsGprPair(int x) const {
        for (int g = 0; g < 32; ++g) {
            if (gpr_xmm_pin[g] == x && gpr_xmm_partner[g] >= 0) return true;
        }
        return false;
    }

    // A vector, or a scalar in the low half of a register. The high half of an integer is zero, unless
    // `in_place`: the caller then reads the half given by xmm_lane, and the other may hold anything.
    Xmm ValXmm(u32 v, bool in_place = false) {
        if (IsZeroVec(v)) {
            const Xmm t = ScratchXmm();
            c.vxorps(t, t, t);
            return t;
        }
        Loc& l = L(v);
        if (!l.defined) {
            Fail("use of an undefined value");
            return xmm0;
        }
        if (l.xmm >= 0) {
            locked_xmm |= 1u << l.xmm;
            const bool integer = !xmm_class[v - base] && !(I(v).type & kU128);
            if (!in_place && (l.xmm_lane == 1 || (integer && l.alias && HoldsGprPair(l.xmm)))) {
                const Xmm t = ScratchXmm();
                l.xmm_lane == 1 ? c.vpsrldq(t, X(l.xmm), 8) : c.vmovq(t, X(l.xmm));
                return t;
            }
            return X(l.xmm);
        }
        if (l.gpr >= 0) {
            const Xmm t = ScratchXmm();
            c.vmovq(t, R(l.gpr));
            return t;
        }
        const int r = AllocXmm(static_cast<int>(v));
        if (I(v).type & kU128) {
            c.vmovups(X(r), ptr[rsp + 16 * l.slot]);
        } else {
            // Scalar spills only need the low 64 bits. A full-width reload immediately
            // before VSQRTSS can also leave its old input visible under Rosetta.
            c.vmovq(X(r), qword[rsp + 16 * l.slot]);
            if (!xmm_class[v - base]) {
                xmm_owner[r] = kScratchOwner;
                return X(r);
            }
        }
        free_slots.push_back(l.slot);
        l.slot = -1;
        l.xmm = static_cast<s8>(r);
        return X(r);
    }

    bool IsImm(const InstRec& i, int a) const { return i.args[a].kind == 2; }
    // FPCompare's third argument asks for an invalid exception on a quiet NaN too (FCMPE, FCCMPE)
    void EmitFpCompare(u32 g, bool wide, const Xmm& a, const Operand& b) {
        const size_t begin = c.getSize();
        const bool signals = Signals(g);
        CompareFloats(signals, wide, a, b);
        if (signals) RecordFloat(g, begin);
    }
    void CompareFloats(bool signals, bool wide, const Xmm& a, const Operand& b) {
        if (signals) {
            wide ? c.vcomisd(a, b) : c.vcomiss(a, b);
        } else {
            wide ? c.vucomisd(a, b) : c.vucomiss(a, b);
        }
    }
    bool Signals(u32 g) const {
        const InstRec& i = I(g);
        return i.nargs > 2 && IsImm(i, 2) && Imm(i, 2) != 0 && !quiet_compare[Pos(g)];
    }
    // All ones in lane 0 of a scratch register if `cond` holds after the FP compare g, else zero.
    // i: its operands, which the branch may read elsewhere
    Xmm FpCompareMask(const InstRec& i, u32 g, u32 cond, bool wide_mask) {
        // eq, ne, cs, cc, mi, pl, vs, vc, hi, ls, ge, lt, gt, le: the quiet predicates
        static constexpr u8 predicate[14] = {0x00, 0x04, 0x15, 0x11, 0x11, 0x15, 0x03, 0x07, 0x16, 0x12, 0x1D, 0x19, 0x1E, 0x1A};
        const bool wide = i.opcode == O(Op::FPCompare64);
        const bool signals = Signals(g);
        const u8 p = predicate[cond] ^ (signals ? 0x10 : 0);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = IsImm(i, 1) ? Xmm() : ArgXmm(i, 1);
        const Xmm mask = ScratchXmm();
        SetTermPlaces(i, a, b, false, false);
        const size_t begin = c.getSize();
        if (IsImm(i, 1)) {
            EmitWithConstant(Imm(i, 1), [=, this](const Label& at) {
                wide ? c.vcmpsd(mask, a, qword[rip + at], p) : c.vcmpss(mask, a, dword[rip + at], p);
            });
        } else {
            wide ? c.vcmpsd(mask, a, b, p) : c.vcmpss(mask, a, b, p);
        }
        if (signals) RecordFloat(g, begin);
        if (wide_mask && !wide) c.vmovsldup(mask, mask);
        return mask;
    }
    // Between two selects on the same comparison: nothing that calls out or names its scratch registers
    static bool KeepsMask(u16 o) {
        switch (static_cast<Op>(o)) {
        case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV:
        case Op::A64GetS: case Op::A64GetD: case Op::A64GetQ: case Op::VectorGetElement32: case Op::VectorGetElement64:
        case Op::A64SetS: case Op::A64SetD: case Op::Void: case Op::Identity:
            return true;
        default:
            return IsPseudo(o);
        }
    }
    // The mask that a select before g has made for the same condition, or for the opposite one (`inverse`)
    std::optional<Xmm> KeptMask(u32 g, u32 cond, bool wide, bool& inverse) {
        if (mask_reg < 0 || !fused[g - base] || mask_compare != static_cast<u32>(fuse_src[g - base]) || mask_cond >> 1 != cond >> 1 ||
            mask_wide != wide) {
            DropMask();
            return std::nullopt;
        }
        locked_xmm |= 1u << mask_reg;
        inverse = mask_cond != cond;
        return X(mask_reg);
    }
    // Keeps the mask of the select g if one that follows can use it
    void KeepMask(u32 g, u32 cond, bool wide, const Xmm& mask) {
        if (!fused[g - base]) return;
        const u32 from = static_cast<u32>(fuse_src[g - base]);
        mask_last = -1;
        for (u32 k = g - base + 1; k < fused.size() && (KeepsMask(I(base + k).opcode) || skip_inst[k]); ++k) {
            const InstRec& i = I(base + k);
            const u16 same = wide ? O(Op::ConditionalSelect64) : O(Op::ConditionalSelect32);
            if (i.opcode == same && fused[k] && fuse_src[k] == static_cast<s32>(from) && Imm(i, 0) >> 1 == cond >> 1) mask_last = static_cast<int>(k);
        }
        if (mask_last >= 0) {
            mask_reg = mask.getIdx();
            xmm_owner[mask_reg] = kMaskOwner;
            mask_compare = from;
            mask_cond = cond;
            mask_wide = wide;
        }
    }
    // The mask of FpCompareMask for the select g, or of the opposite condition
    Xmm SelectMask(u32 g, u32 compare, u32 cond, bool wide, bool& inverse) {
        if (const std::optional<Xmm> kept = KeptMask(g, cond, wide, inverse)) return *kept;
        inverse = false;
        const Xmm mask = FpCompareMask(I(compare), compare, cond, wide);
        KeepMask(g, cond, wide, mask);
        return mask;
    }
    u64 Imm(const InstRec& i, int a) const { return i.args[a].imm; }
    u32 Ref(const InstRec& i, int a) const { return i.args[a].ref; }

    Reg64 ArgGpr(const InstRec& i, int a) {
        if (IsImm(i, a)) {
            const Reg64 t = ScratchGpr();
            c.mov(t, Imm(i, a));
            return t;
        }
        return ValGpr(Ref(i, a));
    }
    // One instruction that reads the constant at the label. `emit` may run again after the last block:
    // it must not look at the state of this one.
    template <typename F>
    void EmitWithConstant(u64 imm, const F& emit) {
        const Label& at = float_constants[imm];
        const size_t begin = c.getSize();
        emit(at);
        if (loop_poll_open) poll_constants.push_back({begin, c.getSize(), [emit, &at] { emit(at); }});
    }
    // The low 64 bits of x, the rest zero
    void LoadConstant(const Xmm& x, u64 imm) {
        if (imm == 0) {
            c.vxorps(x, x, x);
        } else {
            EmitWithConstant(imm, [this, x](const Label& at) { c.vmovq(x, qword[rip + at]); });
        }
    }
    Xmm ArgXmm(const InstRec& i, int a) {
        if (IsImm(i, a)) {
            const Xmm x = ScratchXmm();
            LoadConstant(x, Imm(i, a));
            return x;
        }
        return ValXmm(Ref(i, a));
    }
    bool FitsImm32(const InstRec& i, int a, bool wide = true) const {
        if (!IsImm(i, a)) {
            return false;
        }
        if (!wide) {
            return true;
        }
        const s64 v = static_cast<s64>(Imm(i, a));
        return v >= INT32_MIN && v <= INT32_MAX;
    }

    // DefGpr(g, a) would take over the register of operand a
    bool DiesInGpr(u32 g, int a) {
        const u32 v = Ref(I(g), a);
        const Loc& l = L(v);
        return l.gpr >= 0 && !l.alias && last[v - base] == Pos(g) && gpr_owner[l.gpr] == static_cast<int>(v);
    }

    // The second operand of a commutative operation is the one to overwrite: it is there already, or dies here
    bool SwapsOperands(u32 g) {
        const InstRec& i = I(g);
        switch (static_cast<Op>(i.opcode)) {
        case Op::Add32: case Op::Add64:
            if (!IsImm(i, 2) || Imm(i, 2) != 0) return false;
            break;
        case Op::And32: case Op::And64: case Op::Or32: case Op::Or64: case Op::Eor32: case Op::Eor64: case Op::Mul32: case Op::Mul64:
            break;
        default:
            return false;
        }
        const u32 k = Pos(g);
        if (i.args[0].kind == 0 || i.args[1].kind != 1 || alu_mem_rhs[k] >= 0 || inplace_pin[k] >= 0 || lea_pin[k] >= 0 ||
            rmw_mem_gpr[k] >= 0) {
            return false;
        }
        if (def_pin[k] >= 0) return L(Ref(i, 1)).gpr == def_pin[k] && (IsImm(i, 0) || L(Ref(i, 0)).gpr != def_pin[k]);
        return !IsImm(i, 0) && !DiesInGpr(g, 0) && DiesInGpr(g, 1);
    }

    void TestImm(const Reg64& a, u32 imm, bool wide) {
        if (imm <= 0x7F) {
            c.test(a.cvt8(), static_cast<u8>(imm));  // same SF (0) and ZF as the full width
        } else {
            wide ? c.test(a, imm) : c.test(a.cvt32(), imm);
        }
    }

    // Result register. Reuses operand a's register when the operand dies here.
    Reg64 DefGpr(u32 g, int reuse_arg = -1) {
        const InstRec& i = I(g);
        if (swap_args && reuse_arg >= 0) reuse_arg ^= 1;
        if (const int pin = def_pin[Pos(g)]; pin >= 0) {
            if (reuse_arg >= 0) {
                const Reg64 s = ArgGpr(i, reuse_arg);
                if (s.getIdx() != pin) c.mov(R(pin), s);
                if (gpr_owner[s.getIdx()] == kScratchOwner) gpr_owner[s.getIdx()] = kFree;
                locked_gpr &= ~(1u << s.getIdx());
            }
            Alias(g, pin, false);
            return R(pin);
        }
        if (reuse_arg >= 0 && i.args[reuse_arg].kind == 1) {
            const u32 v = Ref(i, reuse_arg);
            Loc& l = L(v);
            if (l.gpr >= 0 && !l.alias && last[v - base] == Pos(g) && gpr_owner[l.gpr] == static_cast<int>(v)) {
                const int r = l.gpr;
                // Keep the old value readable until this instruction ends. A second
                // operand may name it too (MUL x,x,x or EXTR x,x,#n). FreeValue
                // checks the owner before releasing the transferred register.
                locked_gpr |= 1u << r;
                gpr_owner[r] = static_cast<int>(g);
                L(g).gpr = static_cast<s8>(r);
                L(g).defined = true;
                return R(r);
            }
        }
        const int r = AllocGpr(static_cast<int>(g));
        L(g).gpr = static_cast<s8>(r);
        L(g).defined = true;
        if (reuse_arg >= 0) {
            const Reg64 s = ArgGpr(i, reuse_arg);
            c.mov(R(r), s);
            if (gpr_owner[s.getIdx()] == kScratchOwner) {
                gpr_owner[s.getIdx()] = kFree;
            }
            if (s.getIdx() != r) {
                locked_gpr &= ~(1u << s.getIdx());
            }
        }
        return R(r);
    }

    Xmm DefXmm(u32 g, int reuse_arg = -1) {
        const InstRec& i = I(g);
        if (const int pin = def_xpin[Pos(g)]; pin >= 0) {
            if (reuse_arg >= 0) {
                const Xmm s = ArgXmm(i, reuse_arg);
                if (s.getIdx() != pin) c.vmovaps(X(pin), s);
                if (xmm_owner[s.getIdx()] == kScratchOwner) xmm_owner[s.getIdx()] = kFree;
                locked_xmm &= ~(1u << s.getIdx());
            }
            Alias(g, pin, true);
            return X(pin);
        }
        if (reuse_arg >= 0 && i.args[reuse_arg].kind == 1) {
            const u32 v = Ref(i, reuse_arg);
            Loc& l = L(v);
            if (l.xmm >= 0 && !l.alias && last[v - base] == Pos(g) && xmm_owner[l.xmm] == static_cast<int>(v)) {
                const int r = l.xmm;
                locked_xmm |= 1u << r;
                xmm_owner[r] = static_cast<int>(g);
                L(g).xmm = static_cast<s8>(r);
                L(g).defined = true;
                return X(r);
            }
        }
        const int r = AllocXmm(static_cast<int>(g));
        L(g).xmm = static_cast<s8>(r);
        L(g).defined = true;
        if (reuse_arg >= 0) {
            const Xmm s = ArgXmm(i, reuse_arg);
            c.vmovaps(X(r), s);
            if (xmm_owner[s.getIdx()] == kScratchOwner) {
                xmm_owner[s.getIdx()] = kFree;
            }
            if (s.getIdx() != r) {
                locked_xmm &= ~(1u << s.getIdx());
            }
        }
        return X(r);
    }

    void Alias(u32 g, int host, bool xmm, u8 lane = 0) {
        Loc& l = L(g);
        l.alias = true;
        l.defined = true;
        l.xmm_lane = lane;
        if (xmm) {
            l.xmm = static_cast<s8>(host);
        } else {
            l.gpr = static_cast<s8>(host);
        }
    }

    // ---- cold helper calls ------------------------------------------------------------------------
    struct SaveSet {
        u32 gpr = 0, xmm = 0;
    };
    SaveSet LiveVolatile() const {
        SaveSet s;
        // Always save r8 (index 3 in kVolatileGpr): it holds global pin X19 (Windows-volatile).
        s.gpr = (1u << 3) | (PinX8() ? 1u << 6 : 0u);
        for (int k = 0; k < 7; ++k) {
            const int r = kVolatileGpr[k];
            if (gpr_owner[r] >= 0 || gpr_owner[r] == kPageBaseOwner || (gpr_local_pin_mask & (1u << r))) {
                s.gpr |= 1u << k;
            }
        }
        for (int r = 0; r < 6; ++r) {
            if (xmm_owner[r] >= 0 || (xmm_local_pin_mask & (1u << r))) {
                s.xmm |= 1u << r;
            }
        }
        return s;
    }
    bool HasEvexPins() const {
        return std::any_of(xmm_gpr_pins.begin(), xmm_gpr_pins.end(), [](const XmmGprPin& p) { return p.host_xmm >= 16; });
    }
    // `offset`: bytes pushed since the `sub rsp, ColdSub()`
    void SaveEvexPins(int offset = 0) {
        for (const XmmGprPin& p : xmm_gpr_pins) {
            if (p.host_xmm >= 16) c.vmovups(ptr[rsp + offset + kEvexSave + 16 * (p.host_xmm - 16)], X(p.host_xmm));
        }
    }
    void RestoreEvexPins(int offset = 0) {
        for (const XmmGprPin& p : xmm_gpr_pins) {
            if (p.host_xmm >= 16) c.vmovups(X(p.host_xmm), ptr[rsp + offset + kEvexSave + 16 * (p.host_xmm - 16)]);
        }
    }
    void Save(SaveSet s) {
        used_cpp_call = true;
        for (int k = 0; k < 7; ++k) {
            if (s.gpr >> k & 1) {
                c.mov(qword[rsp + kGprSave + 8 * k], R(kVolatileGpr[k]));
            }
        }
        for (int r = 0; r < 6; ++r) {
            if (s.xmm >> r & 1) {
                c.vmovups(ptr[rsp + kXmmSave + 16 * r], X(r));
            }
        }
        SaveEvexPins();
    }
    void Restore(SaveSet s) {
        for (int k = 0; k < 7; ++k) {
            if (s.gpr >> k & 1) {
                c.mov(R(kVolatileGpr[k]), qword[rsp + kGprSave + 8 * k]);
            }
        }
        for (int r = 0; r < 6; ++r) {
            if (s.xmm >> r & 1) {
                c.vmovups(X(r), ptr[rsp + kXmmSave + 16 * r]);
            }
        }
        RestoreEvexPins();
    }

    // ---- guest state -------------------------------------------------------------------------------
    static int GprOffset(int g) { return kStX + 8 * g; }  // 31 = sp

    void FlushAllPins() {
        for (const auto& [g, h] : kGlobalGprPins) {
            c.mov(qword[r15 + GprOffset(g)], R(h));
        }
        if (PinX8()) c.mov(qword[r15 + GprOffset(8)], r11);
        for (const auto& [q, h] : kGlobalXmmPins) {
            c.vmovups(ptr[r15 + kStV + 16 * q], X(h));
        }
    }
    void LoadAllPins() {
        for (const auto& [g, h] : kGlobalGprPins) {
            c.mov(R(h), qword[r15 + GprOffset(g)]);
        }
        if (PinX8()) c.mov(r11, qword[r15 + GprOffset(8)]);
        for (const auto& [q, h] : kGlobalXmmPins) {
            c.vmovups(X(h), ptr[r15 + kStV + 16 * q]);
        }
    }
    bool HasLocalPins() const {
        return !local_gpr_pins.empty() || !local_q_pins.empty() || !borrowed_scratch_xmms.empty() ||
               !xmm_gpr_pins.empty() || wt_map_reg >= 0;
    }
    int BlockRegion(size_t bi) const {
        return bi < block_region.size() ? block_region[bi] : 0;
    }
    bool RegionHasLocalPins(int region_id) const {
        if (region_id <= 0 || region_id >= static_cast<int>(regions.size())) {
            return HasLocalPins();
        }
        return regions[region_id].has_local_pins;
    }
    int GlobalGprHost(int g) const {
        for (const auto& [gg, hh] : kGlobalGprPins) {
            if (gg == g) return hh;
        }
        if (g == 8 && PinX8()) return 11;
        return -1;
    }
    int GlobalGprForHost(int h) const {
        for (const auto& [gg, hh] : kGlobalGprPins) {
            if (hh == h) return gg;
        }
        if (h == 11 && PinX8()) return 8;
        return -1;
    }
    static int GlobalQHost(int q) {
        for (const auto& [qq, hx] : kGlobalXmmPins) {
            if (qq == q) return hx;
        }
        return -1;
    }
    static int GlobalQForHost(int hx) {
        for (const auto& [qq, h] : kGlobalXmmPins) {
            if (h == hx) return qq;
        }
        return -1;
    }
    bool IsGlobalGpr(int g) const { return GlobalGprHost(g) >= 0; }
    static bool IsGlobalQ(int q) { return GlobalQHost(q) >= 0; }

    struct SkippedCallFlush {
        struct GprItem { int guest; int host; bool store_guest; int restore_global; };
        struct QItem { int guest; int host; bool store_guest; int restore_global; };
        struct XmmGprItem { XmmGprPin pin; bool flush_lo; bool flush_hi; };
        std::vector<GprItem> gprs;
        std::vector<QItem> qs;
        std::vector<XmmGprItem> xmm_gprs;
        bool Empty() const { return gprs.empty() && qs.empty() && xmm_gprs.empty(); }
    };

    void EmitSkippedCallFlush(const SkippedCallFlush& skipped) {
        // Phase 1: store all skipped dirty guest registers to AotGuestState (never touches rax).
        for (const SkippedCallFlush::GprItem& g : skipped.gprs) {
            if (g.store_guest && g.guest >= 0) {
                c.mov(qword[r15 + GprOffset(g.guest)], R(g.host));
            }
        }
        for (const SkippedCallFlush::QItem& q : skipped.qs) {
            if (q.store_guest && q.guest >= 0) {
                c.vmovups(ptr[r15 + kStV + 16 * q.guest], X(q.host));
            }
        }
        for (const SkippedCallFlush::XmmGprItem& x : skipped.xmm_gprs) {
            EmitFlushXmmPin(x.pin, x.flush_lo, x.flush_hi);
        }
        // Phase 2: restore borrowed global pins from AotGuestState so host trampoline flushes exact state.
        for (const SkippedCallFlush::GprItem& g : skipped.gprs) {
            if (g.restore_global >= 0) {
                c.mov(R(g.host), qword[r15 + GprOffset(g.restore_global)]);
            }
        }
        for (const SkippedCallFlush::QItem& q : skipped.qs) {
            if (q.restore_global >= 0) {
                c.vmovups(X(q.host), ptr[r15 + kStV + 16 * q.restore_global]);
            }
        }
    }
    void ActivateRegion(int region_id) {
        if (region_id < 0 || region_id >= static_cast<int>(regions.size())) return;
        const PinRegion& reg = regions[region_id];
        std::copy(std::begin(reg.gpr_pin), std::end(reg.gpr_pin), std::begin(gpr_pin));
        std::copy(std::begin(reg.q_pin), std::end(reg.q_pin), std::begin(q_pin));
        gpr_local_pin_mask = reg.gpr_local_pin_mask;
        xmm_local_pin_mask = reg.xmm_local_pin_mask;
    }
    // 2-phase register transition between two pin regions via [r15+off].
    // Preserves rax, rcx, rdx, xmm0..xmm3, rsp, r14, r15, and x86 RFLAGS.
    void EmitTransition(int from_r, int to_r, u32 dirty_gpr_mask, u32 dirty_q_mask) {
        if (from_r == to_r) return;
        const PinRegion& A = regions[from_r];
        const PinRegion& B = regions[to_r];
        for (int h = 0; h < 16; ++h) {
            const int g_old = A.host_gpr_guest[h];
            if (g_old < 0 || B.host_gpr_guest[h] == g_old) continue;
            if (IsGlobalGpr(g_old) || ((dirty_gpr_mask >> g_old) & 1u)) {
                c.mov(qword[r15 + GprOffset(g_old)], R(h));
            }
        }
        for (int h = 0; h < 16; ++h) {
            const int g_new = B.host_gpr_guest[h];
            if (g_new < 0 || A.host_gpr_guest[h] == g_new) continue;
            c.mov(R(h), qword[r15 + GprOffset(g_new)]);
        }
        for (int hx = 0; hx < 16; ++hx) {
            const int q_old = A.host_xmm_guest[hx];
            if (q_old < 0 || B.host_xmm_guest[hx] == q_old) continue;
            if (IsGlobalQ(q_old) || ((dirty_q_mask >> q_old) & 1u)) {
                c.vmovups(ptr[r15 + kStV + 16 * q_old], X(hx));
            }
        }
        for (int hx = 0; hx < 16; ++hx) {
            const int q_new = B.host_xmm_guest[hx];
            if (q_new < 0 || A.host_xmm_guest[hx] == q_new) continue;
            c.vmovups(X(hx), ptr[r15 + kStV + 16 * q_new]);
        }
    }
    bool RegionHostGprKept(const PinRegion& reg, int h, const AotCalleeSummary* callee) const {
        if (!callee || !callee->Valid()) return false;
        const int g_old = reg.host_gpr_guest[h];
        if (g_old < 0 || GlobalGprHost(g_old) == h) return false;
        if ((callee->host_gpr_clobbered & (1u << h)) || (callee->gpr_read & (1u << g_old)) ||
            (callee->gpr_written & (1u << g_old))) return false;
        const int g_home = GlobalGprForHost(h);
        if (g_home >= 0 && ((callee->gpr_read & (1u << g_home)) || (callee->gpr_written & (1u << g_home)))) {
            return false;
        }
        return true;
    }
    bool RegionHostXmmKept(const PinRegion& reg, int hx, const AotCalleeSummary* callee) const {
        if (!callee || !callee->Valid()) return false;
        const int q_old = reg.host_xmm_guest[hx];
        if (q_old < 0 || GlobalQHost(q_old) == hx) return false;
        if ((callee->host_xmm_clobbered & (1u << hx)) || (callee->q_read & (1u << q_old)) ||
            (callee->q_written & (1u << q_old))) return false;
        const int q_home = GlobalQForHost(hx);
        if (q_home >= 0 && ((callee->q_read & (1u << q_home)) || (callee->q_written & (1u << q_home)))) {
            return false;
        }
        return true;
    }
    void FlushRegionToGlobalAbi(int region_id, u32 mask = ~0u, u32 q_mask = ~0u, const AotCalleeSummary* callee = nullptr,
                                SkippedCallFlush* skipped = nullptr) {
        if (region_id <= 0 || region_id >= static_cast<int>(regions.size())) {
            FlushLocalPins(mask, q_mask, callee, skipped);
            return;
        }
        const bool can_skip = callee && callee->Valid() && (skipped != nullptr || callee->NoFault());
        const AotCalleeSummary* eff = can_skip ? callee : nullptr;
        const PinRegion& reg = regions[region_id];
        for (int h = 0; h < 16; ++h) {
            const int g_old = reg.host_gpr_guest[h];
            if (g_old < 0 || GlobalGprHost(g_old) == h) continue;
            const bool dirty = IsGlobalGpr(g_old) || ((mask >> g_old) & 1u);
            if (RegionHostGprKept(reg, h, eff)) {
                const int g_home = GlobalGprForHost(h);
                if (skipped && (dirty || g_home >= 0)) {
                    skipped->gprs.push_back({g_old, h, dirty, g_home});
                }
                continue;
            }
            if (dirty) {
                c.mov(qword[r15 + GprOffset(g_old)], R(h));
            }
        }
        for (const auto& [g, h_glob] : kGlobalGprPins) {
            if (reg.host_gpr_guest[h_glob] != g) {
                if (RegionHostGprKept(reg, h_glob, eff)) continue;
                c.mov(R(h_glob), qword[r15 + GprOffset(g)]);
            }
        }
        if (PinX8() && reg.host_gpr_guest[11] != 8) {
            if (!RegionHostGprKept(reg, 11, eff)) {
                c.mov(r11, qword[r15 + GprOffset(8)]);
            }
        }
        for (int hx = 0; hx < 16; ++hx) {
            const int q_old = reg.host_xmm_guest[hx];
            if (q_old < 0 || GlobalQHost(q_old) == hx) continue;
            const bool dirty = IsGlobalQ(q_old) || ((q_mask >> q_old) & 1u);
            if (RegionHostXmmKept(reg, hx, eff)) {
                const int q_home = GlobalQForHost(hx);
                if (skipped && (dirty || q_home >= 0)) {
                    skipped->qs.push_back({q_old, hx, dirty, q_home});
                }
                continue;
            }
            if (dirty) {
                c.vmovups(ptr[r15 + kStV + 16 * q_old], X(hx));
            }
        }
        for (const auto& [q, hx_glob] : kGlobalXmmPins) {
            if (reg.host_xmm_guest[hx_glob] != q) {
                if (RegionHostXmmKept(reg, hx_glob, eff)) continue;
                c.vmovups(X(hx_glob), ptr[r15 + kStV + 16 * q]);
            }
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
            const bool host_kept = p.host_xmm < 16 && eff && !(eff->host_xmm_clobbered & (1u << p.host_xmm));
            const bool skip_lo = host_kept && !(eff->gpr_read & (1u << p.g_lo)) && !(eff->gpr_written & (1u << p.g_lo));
            const bool skip_hi = host_kept && p.g_hi >= 0 && !(eff->gpr_read & (1u << p.g_hi)) && !(eff->gpr_written & (1u << p.g_hi));
            const bool want_lo = p.written_lo && ((mask >> p.g_lo) & 1u);
            const bool want_hi = p.g_hi >= 0 && p.written_hi && ((mask >> p.g_hi) & 1u);
            if (skipped && ((want_lo && skip_lo) || (want_hi && skip_hi))) {
                skipped->xmm_gprs.push_back({p, want_lo && skip_lo, want_hi && skip_hi});
            }
            EmitFlushXmmPin(p, want_lo && !skip_lo, want_hi && !skip_hi);
        }
    }
    void ReloadRegionFromGlobalAbi(int region_id, u32 live_mask = ~0u, u32 live_q_mask = ~0u, const AotCalleeSummary* callee = nullptr,
                                   bool had_skipped_support = false) {
        if (region_id <= 0 || region_id >= static_cast<int>(regions.size())) {
            ReloadLocalPins(live_mask, live_q_mask, callee, had_skipped_support);
            return;
        }
        const bool can_skip = callee && callee->Valid() && (had_skipped_support || callee->NoFault());
        const AotCalleeSummary* eff = can_skip ? callee : nullptr;
        const PinRegion& reg = regions[region_id];
        for (const auto& [g, h_glob] : kGlobalGprPins) {
            if (reg.host_gpr_guest[h_glob] != g) {
                if (RegionHostGprKept(reg, h_glob, eff)) continue;
                c.mov(qword[r15 + GprOffset(g)], R(h_glob));
            }
        }
        if (PinX8() && reg.host_gpr_guest[11] != 8) {
            if (!RegionHostGprKept(reg, 11, eff)) {
                c.mov(qword[r15 + GprOffset(8)], r11);
            }
        }
        for (int h = 0; h < 16; ++h) {
            const int g_new = reg.host_gpr_guest[h];
            if (g_new < 0 || GlobalGprHost(g_new) == h) continue;
            if (RegionHostGprKept(reg, h, eff)) continue;
            c.mov(R(h), qword[r15 + GprOffset(g_new)]);
        }
        for (const auto& [q, hx_glob] : kGlobalXmmPins) {
            if (reg.host_xmm_guest[hx_glob] != q) {
                if (RegionHostXmmKept(reg, hx_glob, eff)) continue;
                c.vmovups(ptr[r15 + kStV + 16 * q], X(hx_glob));
            }
        }
        for (int hx = 0; hx < 16; ++hx) {
            const int q_new = reg.host_xmm_guest[hx];
            if (q_new < 0 || GlobalQHost(q_new) == hx) continue;
            if (RegionHostXmmKept(reg, hx, eff)) continue;
            c.vmovups(X(hx), ptr[r15 + kStV + 16 * q_new]);
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
            const bool host_kept = p.host_xmm < 16 && callee && callee->Valid() && !(callee->host_xmm_clobbered & (1u << p.host_xmm));
            const bool lo_kept = host_kept && !(callee->gpr_written & (1u << p.g_lo));
            const bool hi_kept = host_kept && p.g_hi >= 0 && !(callee->gpr_written & (1u << p.g_hi));
            const bool lo = ((p.written_lo && !CallLiveness()) || ((live_mask >> p.g_lo) & 1u)) && !lo_kept;
            const bool hi = p.g_hi >= 0 && ((p.written_hi && !CallLiveness()) || ((live_mask >> p.g_hi) & 1u)) && !hi_kept;
            EmitLoadXmmPin(p, lo, hi);
        }
        if (wt_map_reg >= 0) {
            // The flush gave a borrowed register back to its guest register: no callee can keep the map there
            const bool wt_kept = wt_map_borrowed_global < 0 && callee && callee->Valid() &&
                                 !(callee->host_gpr_clobbered & (1u << wt_map_reg));
            if (!wt_kept) {
                c.mov(R(wt_map_reg), qword[r15 + kStWtMap]);
            }
        }
    }
    void EmitLoadXmmPin(const XmmGprPin& p, bool load_lo, bool load_hi) {
        if (!load_lo && !load_hi) return;
        const Xmm x = X(p.host_xmm);
        if (load_lo && load_hi && p.g_hi == p.g_lo + 1) {
            c.vmovups(x, ptr[r15 + GprOffset(p.g_lo)]);
        } else {
            if (load_lo) {
                if (p.g_hi >= 0 && !load_hi) {
                    c.vpinsrq(x, x, qword[r15 + GprOffset(p.g_lo)], 0);
                } else {
                    c.vmovq(x, qword[r15 + GprOffset(p.g_lo)]);
                }
            }
            if (load_hi && p.g_hi >= 0) {
                c.vpinsrq(x, x, qword[r15 + GprOffset(p.g_hi)], 1);
            }
        }
    }
    void EmitFlushXmmPin(const XmmGprPin& p, bool flush_lo, bool flush_hi) {
        if (!flush_lo && !flush_hi) return;
        const Xmm x = X(p.host_xmm);
        if (flush_lo && flush_hi && p.g_hi == p.g_lo + 1) {
            c.vmovups(ptr[r15 + GprOffset(p.g_lo)], x);
        } else {
            if (flush_lo) {
                c.vmovq(qword[r15 + GprOffset(p.g_lo)], x);
            }
            if (flush_hi && p.g_hi >= 0) {
                c.vpextrq(qword[r15 + GprOffset(p.g_hi)], x, 1);
            }
        }
    }
    void LoadLocalPins() {
        for (const LocalGprPin& p : local_gpr_pins) {
            if (p.borrowed_global >= 0) {
                c.mov(qword[r15 + GprOffset(p.borrowed_global)], R(p.host));
            }
            if (!p.skip_entry_load) {
                c.mov(R(p.host), qword[r15 + GprOffset(p.guest)]);
            }
        }
        for (const LocalQPin& p : local_q_pins) {
            if (p.borrowed_global >= 0) {
                c.vmovups(ptr[r15 + kStV + 16 * p.borrowed_global], X(p.host));
            }
            if (!p.skip_entry_load) {
                c.vmovups(X(p.host), ptr[r15 + kStV + 16 * p.guest]);
            }
        }
        for (const BorrowedScratchXmm& b : borrowed_scratch_xmms) {
            c.vmovups(ptr[r15 + kStV + 16 * b.borrowed_global], X(b.host));
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
            EmitLoadXmmPin(p, !p.skip_entry_lo, p.g_hi >= 0 && !p.skip_entry_hi);
        }
        if (wt_map_reg >= 0) {
            if (wt_map_borrowed_global >= 0) {
                c.mov(qword[r15 + GprOffset(wt_map_borrowed_global)], R(wt_map_reg));
            }
            c.mov(R(wt_map_reg), qword[r15 + kStWtMap]);
        }
    }
    void ReloadLocalPins(u32 live_mask, u32 live_q_mask = ~0u, const AotCalleeSummary* callee = nullptr,
                         bool had_skipped_support = false) {
        const bool has_sum = callee && callee->Valid();
        const bool can_skip_swap = has_sum && (had_skipped_support || callee->NoFault());
        for (const LocalGprPin& p : local_gpr_pins) {
            const bool host_kept = has_sum && !(callee->host_gpr_clobbered & (1u << p.host)) && !(callee->gpr_written & (1u << p.guest));
            const bool skip_swap = host_kept && p.borrowed_global >= 0 && can_skip_swap &&
                                   !(callee->gpr_read & (1u << p.borrowed_global)) &&
                                   !(callee->gpr_written & (1u << p.borrowed_global));
            if (p.borrowed_global >= 0 && !skip_swap) {
                c.mov(qword[r15 + GprOffset(p.borrowed_global)], R(p.host));
            }
            if (((p.written && !CallLiveness()) || ((live_mask >> p.guest) & 1u)) && !(host_kept && (p.borrowed_global < 0 || skip_swap))) {
                c.mov(R(p.host), qword[r15 + GprOffset(p.guest)]);
            }
        }
        for (const LocalQPin& p : local_q_pins) {
            const bool host_kept = has_sum && !(callee->host_xmm_clobbered & (1u << p.host)) && !(callee->q_written & (1u << p.guest));
            const bool skip_swap = host_kept && p.borrowed_global >= 0 && can_skip_swap &&
                                   !(callee->q_read & (1u << p.borrowed_global)) &&
                                   !(callee->q_written & (1u << p.borrowed_global));
            if (p.borrowed_global >= 0 && !skip_swap) {
                c.vmovups(ptr[r15 + kStV + 16 * p.borrowed_global], X(p.host));
            }
            if (((p.written && !CallLiveness()) || ((live_q_mask >> p.guest) & 1u)) && !(host_kept && (p.borrowed_global < 0 || skip_swap))) {
                c.vmovups(X(p.host), ptr[r15 + kStV + 16 * p.guest]);
            }
        }
        for (const BorrowedScratchXmm& b : borrowed_scratch_xmms) {
            const bool host_kept = has_sum && !(callee->host_xmm_clobbered & (1u << b.host));
            const bool skip_swap = host_kept && can_skip_swap &&
                                   !(callee->q_read & (1u << b.borrowed_global)) &&
                                   !(callee->q_written & (1u << b.borrowed_global));
            if (!skip_swap) {
                c.vmovups(ptr[r15 + kStV + 16 * b.borrowed_global], X(b.host));
            }
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
            const bool host_kept = p.host_xmm < 16 && has_sum && !(callee->host_xmm_clobbered & (1u << p.host_xmm));
            const bool lo_kept = host_kept && !(callee->gpr_written & (1u << p.g_lo));
            const bool hi_kept = host_kept && p.g_hi >= 0 && !(callee->gpr_written & (1u << p.g_hi));
            const bool lo = ((p.written_lo && !CallLiveness()) || ((live_mask >> p.g_lo) & 1u)) && !lo_kept;
            const bool hi = p.g_hi >= 0 && ((p.written_hi && !CallLiveness()) || ((live_mask >> p.g_hi) & 1u)) && !hi_kept;
            EmitLoadXmmPin(p, lo, hi);
        }
        if (wt_map_reg >= 0) {
            const bool wt_kept = has_sum && !(callee->host_gpr_clobbered & (1u << wt_map_reg));
            const bool skip_swap = wt_kept && wt_map_borrowed_global >= 0 && can_skip_swap &&
                                   !(callee->gpr_read & (1u << wt_map_borrowed_global)) &&
                                   !(callee->gpr_written & (1u << wt_map_borrowed_global));
            if (wt_map_borrowed_global >= 0 && !skip_swap) {
                c.mov(qword[r15 + GprOffset(wt_map_borrowed_global)], R(wt_map_reg));
            }
            if (!(wt_kept && (wt_map_borrowed_global < 0 || skip_swap))) {
                c.mov(R(wt_map_reg), qword[r15 + kStWtMap]);
            }
        }
    }
    void FlushLocalPins(u32 mask = ~0u, u32 q_mask = ~0u, const AotCalleeSummary* callee = nullptr,
                        SkippedCallFlush* skipped = nullptr) {
        const bool has_sum = callee && callee->Valid();
        const bool can_skip = has_sum && (skipped != nullptr || callee->NoFault());
        for (const LocalGprPin& p : local_gpr_pins) {
            const bool host_kept = has_sum && !(callee->host_gpr_clobbered & (1u << p.host)) && !(callee->gpr_written & (1u << p.guest));
            const bool skip_swap = host_kept && p.borrowed_global >= 0 && can_skip &&
                                   !(callee->gpr_read & (1u << p.borrowed_global)) &&
                                   !(callee->gpr_written & (1u << p.borrowed_global));
            const bool skip_flush = host_kept && can_skip && !(callee->gpr_read & (1u << p.guest)) &&
                                    (p.borrowed_global < 0 || skip_swap);
            const bool want_store = p.written && ((mask >> p.guest) & 1u);
            if (skipped && ((want_store && skip_flush) || (p.borrowed_global >= 0 && skip_swap))) {
                skipped->gprs.push_back({p.guest, p.host, want_store && skip_flush, skip_swap ? p.borrowed_global : -1});
            }
            if (want_store && !skip_flush) {
                c.mov(qword[r15 + GprOffset(p.guest)], R(p.host));
            }
            if (p.borrowed_global >= 0 && !skip_swap) {
                c.mov(R(p.host), qword[r15 + GprOffset(p.borrowed_global)]);
            }
        }
        for (const LocalQPin& p : local_q_pins) {
            const bool host_kept = has_sum && !(callee->host_xmm_clobbered & (1u << p.host)) && !(callee->q_written & (1u << p.guest));
            const bool skip_swap = host_kept && p.borrowed_global >= 0 && can_skip &&
                                   !(callee->q_read & (1u << p.borrowed_global)) &&
                                   !(callee->q_written & (1u << p.borrowed_global));
            const bool skip_flush = host_kept && can_skip && !(callee->q_read & (1u << p.guest)) &&
                                    (p.borrowed_global < 0 || skip_swap);
            const bool want_store = p.written && ((q_mask >> p.guest) & 1u);
            if (skipped && ((want_store && skip_flush) || (p.borrowed_global >= 0 && skip_swap))) {
                skipped->qs.push_back({p.guest, p.host, want_store && skip_flush, skip_swap ? p.borrowed_global : -1});
            }
            if (want_store && !skip_flush) {
                c.vmovups(ptr[r15 + kStV + 16 * p.guest], X(p.host));
            }
            if (p.borrowed_global >= 0 && !skip_swap) {
                c.vmovups(X(p.host), ptr[r15 + kStV + 16 * p.borrowed_global]);
            }
        }
        for (const BorrowedScratchXmm& b : borrowed_scratch_xmms) {
            const bool host_kept = has_sum && !(callee->host_xmm_clobbered & (1u << b.host));
            const bool skip_swap = host_kept && can_skip &&
                                   !(callee->q_read & (1u << b.borrowed_global)) &&
                                   !(callee->q_written & (1u << b.borrowed_global));
            if (skipped && skip_swap) {
                skipped->qs.push_back({-1, b.host, false, b.borrowed_global});
            }
            if (!skip_swap) {
                c.vmovups(X(b.host), ptr[r15 + kStV + 16 * b.borrowed_global]);
            }
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
            const bool host_kept = p.host_xmm < 16 && has_sum && !(callee->host_xmm_clobbered & (1u << p.host_xmm));
            const bool skip_lo = host_kept && can_skip && !(callee->gpr_read & (1u << p.g_lo)) && !(callee->gpr_written & (1u << p.g_lo));
            const bool skip_hi = host_kept && p.g_hi >= 0 && can_skip && !(callee->gpr_read & (1u << p.g_hi)) && !(callee->gpr_written & (1u << p.g_hi));
            const bool want_lo = p.written_lo && ((mask >> p.g_lo) & 1u);
            const bool want_hi = p.g_hi >= 0 && p.written_hi && ((mask >> p.g_hi) & 1u);
            if (skipped && ((want_lo && skip_lo) || (want_hi && skip_hi))) {
                skipped->xmm_gprs.push_back({p, want_lo && skip_lo, want_hi && skip_hi});
            }
            EmitFlushXmmPin(p, want_lo && !skip_lo, want_hi && !skip_hi);
        }
        if (wt_map_reg >= 0 && wt_map_borrowed_global >= 0) {
            const bool wt_kept = has_sum && !(callee->host_gpr_clobbered & (1u << wt_map_reg));
            const bool skip_swap = wt_kept && can_skip &&
                                   !(callee->gpr_read & (1u << wt_map_borrowed_global)) &&
                                   !(callee->gpr_written & (1u << wt_map_borrowed_global));
            if (skipped && skip_swap) {
                skipped->gprs.push_back({-1, wt_map_reg, false, wt_map_borrowed_global});
            }
            if (!skip_swap) {
                c.mov(R(wt_map_reg), qword[r15 + GprOffset(wt_map_borrowed_global)]);
            }
        }
    }
    int ColdSub() const { return (zero_frame ? kColdSubZero : kColdSubFramed) + (HasEvexPins() ? kEvexSaveSize : 0); }
    void SetExit(u32 reason) { c.mov(dword[r15 + kStExit], reason); }

    // ---- conditions ---------------------------------------------------------------------------------
    // Test of an ARM condition on the packed NZCV in GuestState
    // The caller or a callee may have left the host form (kHostFlags): never seen in practice
    void NeedArmFlags() {
        if (flags_written || flags_arm_in[cur_bi]) return;
        Label host, back;
        c.test(byte[r15 + kStNZCV + 1], kHostFlags >> 8);
        c.jnz(host, CodeGenerator::T_NEAR);
        c.L(back);
        deferred.push_back([this, host, back]() mutable {
            c.L(host);
            c.push(rax);
            c.push(rdx);
            c.mov(eax, dword[r15 + kStNZCV]);
            Label integer, done;
            c.test(al, kHostFloat);
            c.jz(integer);
            c.push(rcx);
            c.mov(ecx, eax);
            c.shr(ecx, 6);
            c.and_(ecx, 0x14);  // CF at bit 2, PF at bit 4: unordered is the only one with PF
            c.shr(eax, 14 - 3);
            c.and_(eax, 8);     // ZF at bit 3
            c.or_(ecx, eax);
            c.mov(eax, 0x682);  // by 4: greater 2, less 8, equal 6
            c.shr(eax, cl);
            c.and_(eax, 0xF);
            c.test(cl, 0x10);
            c.mov(ecx, 3);        // unordered
            c.cmovnz(eax, ecx);
            c.shl(eax, 28);
            c.pop(rcx);
            c.jmp(done);
            c.L(integer);
            c.mov(edx, eax);
            c.not_(edx);
            c.and_(edx, kHostCarry);
            c.shl(edx, 7);
            c.and_(eax, 0xC101u);
            c.xor_(eax, edx);
            c.imul(eax, eax, 0x10210000u);
            c.and_(eax, 0xF0000000u);
            c.L(done);
            c.mov(dword[r15 + kStNZCV], eax);
            c.pop(rdx);
            c.pop(rax);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
        flags_written = true;
    }

    CC PackedCond(u32 cond, s32 src) {
        if (src < 0) NeedArmFlags();
        const Address mem = dword[r15 + kStNZCV];
        const Reg32 reg = src < 0 ? Reg32() : ValGpr(static_cast<u32>(src)).cvt32();
        const Operand& nz = src < 0 ? static_cast<const Operand&>(mem) : reg;
        const u32 base_c = cond & ~1u;
        CC cc;
        switch (base_c) {
        case 0: c.bt(nz, 30); cc = kB; break;
        case 2: c.bt(nz, 29); cc = kB; break;
        case 4: c.bt(nz, 31); cc = kB; break;
        case 6: c.bt(nz, 28); cc = kB; break;
        case 8: {
            const Reg64 t = ScratchGpr();
            c.mov(t.cvt32(), nz);
            c.and_(t.cvt32(), 0x60000000);
            c.cmp(t.cvt32(), 0x20000000);
            cc = kE;
            break;
        }
        case 10:
        case 12: {
            const Reg64 u = ScratchGpr();
            c.mov(u.cvt32(), nz);
            c.shr(u.cvt32(), 3);
            c.xor_(u.cvt32(), nz);  // bit 28 = N ^ V, bit 30 = Z
            if (base_c == 10) {
                c.bt(u.cvt32(), 28);
                cc = kAE;
            } else {
                c.test(u.cvt32(), 0x50000000);
                cc = kE;
            }
            break;
        }
        default:
            return kAlways;
        }
        // odd conditions are the negations
        return (cond & 1) ? CC(cc ^ 1) : cc;
    }

    // Host flags for consumer g's condition: re-emits the fused compare or tests the packed flags
    CC CondFor(u32 consumer_pos_g, u32 cond, bool use_fused) {
        if (cond >= 14) {
            return kAlways;
        }
        if (use_fused) {
            const u32 opg = static_cast<u32>(fuse_src[consumer_pos_g - base]);
            return CompareFor(I(opg), opg, cond);
        }
        return PackedCond(cond, nzcv_src[consumer_pos_g - base]);
    }

    // Where the operands of a float comparison are: a and b, or b and a. Without a register: a constant
    void SetTermPlaces(const InstRec& i, const Xmm& a, const Xmm& b, bool swap, bool flags_live) {
        using Place = EdgeWrites::Place;
        term_places = {};
        term_places[swap].kind = Place::Xmm;
        term_places[swap].index = static_cast<s16>(a.getIdx());
        if (swap || !IsImm(i, 1)) {
            term_places[!swap].kind = Place::Xmm;
            term_places[!swap].index = static_cast<s16>(b.getIdx());
        } else {
            term_places[1].imm = Imm(i, 1);
        }
        term_places_live = flags_live;
    }
    // Does the comparison op of instruction opg again
    CC CompareFor(const InstRec& op, u32 opg, u32 cond) {
        const bool w = (op.type & kU64) != 0;
        const Src s = SrcOf(op);
        term_places_live = true;
        if (s == Src::FpCmp) {
            const bool wide = op.opcode == O(Op::FPCompare64);
            if (cond < 2) {
                const Xmm mask = FpCompareMask(op, opg, cond, false);
                const Reg64 t = ScratchGpr();
                c.vmovd(t.cvt32(), mask);
                c.test(t.cvt32(), t.cvt32());
                return FusedCC(s, cond);
            }
            const bool swap = FpCmpSwapped(cond);
            const Xmm a = ArgXmm(op, swap ? 1 : 0);
            const int second = swap ? 0 : 1;
            const bool constant = IsImm(op, second) && !swap;
            const Xmm b = constant ? Xmm() : ArgXmm(op, second);
            SetTermPlaces(op, a, b, swap, !swap);
            if (constant) {
                const bool signals = Signals(opg);
                const size_t begin = c.getSize();
                EmitWithConstant(Imm(op, second), [=, this](const Label& at) { CompareFloats(signals, wide, a, wide ? qword[rip + at] : dword[rip + at]); });
                if (signals) RecordFloat(opg, begin);
            } else {
                EmitFpCompare(opg, wide, a, b);
            }
            return FusedCC(s, cond);
        }
        if (test_only[opg - base]) {
            TestImm(ArgGpr(op, 0), static_cast<u32>(Imm(op, 1)), w);
        } else if (s == Src::Logic) {
            const Reg64 r = ValGpr(opg);
            if (w) {
                c.test(r, r);
            } else {
                c.test(r.cvt32(), r.cvt32());
            }
        } else {
            if (s == Src::Sub) {
                if (cmp_mem_arg0[opg - base] >= 0) {
                    const int gg = cmp_mem_arg0[opg - base];
                    const u32 im = static_cast<u32>(Imm(op, 1));
                    w ? c.cmp(qword[r15 + GprOffset(gg)], im) : c.cmp(dword[r15 + GprOffset(gg)], im);
                } else {
                    const Reg64 a = ArgGpr(op, 0);
                    if (FitsImm32(op, 1, w)) {
                        if (w) {
                            c.cmp(a, static_cast<u32>(Imm(op, 1)));
                        } else {
                            c.cmp(a.cvt32(), static_cast<u32>(Imm(op, 1)));
                        }
                    } else if (cmp_mem_arg1[opg - base] >= 0) {
                        const int gg = cmp_mem_arg1[opg - base];
                        if (w) {
                            c.cmp(a, qword[r15 + GprOffset(gg)]);
                        } else {
                            c.cmp(a.cvt32(), dword[r15 + GprOffset(gg)]);
                        }
                    } else {
                        const Reg64 b = ArgGpr(op, 1);
                        if (w) {
                            c.cmp(a, b);
                        } else {
                            c.cmp(a.cvt32(), b.cvt32());
                        }
                    }
                }
            } else {  // Add: same flags as the add itself
                const Reg64 a = ArgGpr(op, 0);
                const Reg64 b = ArgGpr(op, 1);
                const Reg64 t = ScratchGpr();
                c.mov(t, a);
                if (w) {
                    c.add(t, b);
                } else {
                    c.add(t.cvt32(), b.cvt32());
                }
            }
        }
        return FusedCC(s, cond);
    }

    static Src SrcOf(const InstRec& op) {
        switch (static_cast<Op>(op.opcode)) {
        case Op::Sub32: case Op::Sub64:
            return op.args[2].kind == 2 && op.args[2].imm == 1 ? Src::Sub : Src::None;
        case Op::Add32: case Op::Add64:
            return op.args[2].kind == 2 && op.args[2].imm == 0 ? Src::Add : Src::None;
        case Op::And32: case Op::And64: case Op::Or32: case Op::Or64: case Op::Eor32: case Op::Eor64:
        case Op::AndNot32: case Op::AndNot64:
            return Src::Logic;
        case Op::FPCompare32: case Op::FPCompare64:
            return Src::FpCmp;
        default:
            return Src::None;
        }
    }

    // Host flags to the host form of NZCV (kHostFlags) in rax and the state. Keeps RFLAGS.
    void SaveHostFlags(bool sub) {
        c.seto(al);
        c.lahf();
        if (!sub) c.lea(eax, ptr[rax + kHostCarry]);
        c.movzx(eax, ax);
    }

    // Packs live x86 RFLAGS into NZCV: the ARM layout if this function reads it, else the host form.
    // When dst == nullptr (block-edge sink), rax is guaranteed dead and used directly.
    // The flags of a float comparison to the state. Uses rax and rcx
    void PackFloatFlags(bool arm) {
        c.mov(eax, arm ? 0x20000000u : kHostFloat);
        if (arm) {
            c.mov(ecx, 0x60000000u);
            c.cmove(eax, ecx);
            c.mov(ecx, 0x80000000u);
            c.cmovb(eax, ecx);
            c.mov(ecx, 0x30000000u);
            c.cmovp(eax, ecx);
        } else {
            c.lahf();
        }
        c.mov(dword[r15 + kStNZCV], eax);
    }
    void PackFlags(const Reg64* dst, bool sub, bool logic, bool store_nzcv, bool arm) {
        const bool dst_is_rax = dst && dst->getIdx() == 0;
        const bool rax_live = dst != nullptr && !dst_is_rax && (gpr_owner[0] != kFree || (locked_gpr & 1u));
        int save_reg = -1;
        if (rax_live) {
            const Reg64 sv = ScratchGpr();
            save_reg = sv.getIdx();
            c.mov(sv, rax);
        }
        if (!arm) {
            SaveHostFlags(sub);
        } else if (logic) {
            c.lahf();
            c.shl(eax, 16);
            c.and_(eax, 0xC0000000u);
        } else {
            c.seto(al);
            c.lahf();
            c.and_(eax, 0xC101u);
            if (sub) {
                c.xor_(eax, 0x0100u);
            }
            c.imul(eax, eax, 0x10210000u);
            c.and_(eax, 0xF0000000u);
        }
        if (store_nzcv) {
            c.mov(dword[r15 + kStNZCV], eax);
        }
        if (dst && !dst_is_rax) {
            c.mov(dst->cvt32(), eax);
        }
        if (save_reg >= 0) {
            c.mov(rax, R(save_reg));
        }
    }

    // ---- flags of an op -------------------------------------------------------------------------------
    // Right after the host instruction of op g (its flags are live): computes the pseudo ops
    void CapturePseudo(u32 g, bool sub, bool logic = false) {
        for (u32 p : pseudo_of[g - base]) {
            const InstRec& pi = I(p);
            if (pi.opcode == O(Op::GetCarryFromOp)) {
                const Reg64 d = R(AllocGpr(static_cast<int>(p)));
                L(p).gpr = static_cast<s8>(d.getIdx());
                L(p).defined = true;
                Setcc(sub ? kAE : kB, d.cvt8());
                c.movzx(d.cvt32(), d.cvt8());  // movzx preserves RFLAGS
            } else if (pi.opcode == O(Op::GetOverflowFromOp)) {
                const Reg64 d = R(AllocGpr(static_cast<int>(p)));
                L(p).gpr = static_cast<s8>(d.getIdx());
                L(p).defined = true;
                c.seto(d.cvt8());
                c.movzx(d.cvt32(), d.cvt8());  // movzx preserves RFLAGS
            }
        }
        // Carry/overflow are materialized and movzx'd; unlock them so PackFlags never starves for scratch.
        locked_gpr = 0;
        for (u32 p : pseudo_of[g - base]) {
            const InstRec& pi = I(p);
            if (pi.opcode != O(Op::GetNZCVFromOp)) {
                continue;
            }
            const Reg64 d = R(AllocGpr(static_cast<int>(p)));
            L(p).gpr = static_cast<s8>(d.getIdx());
            L(p).defined = true;
            PackFlags(&d, sub, logic, false, arm_flags[p - base]);
        }
    }

    // ---- memory ------------------------------------------------------------------------------------------
    // Fault recovery: one table entry per access, no code. The fault handler redoes the access
    // through the memory callback (aot_fault_site.h). Called right after the access instruction.
    void RecordFault(u32 trap_off, u8 kind, int bytes, int va_idx, int data_idx, s32 disp, u32 imm) {
        if (!opts.fastmem_traps) return;
        NxCpu::Aot::Fault::Site s;
        s.host_offset = trap_off;
        s.resume_offset = static_cast<u32>(c.getSize());
        s.kind = kind;
        s.bytes = static_cast<u8>(bytes);
        s.va_reg = static_cast<u8>(va_idx);
        s.data_reg = static_cast<u8>(data_idx);
        s.disp = disp;
        s.imm = imm;
        if (access_id & NxCpu::Aot::Fault::kSiteChecked) s.host_offset = checked_off;
        if (kind != NxCpu::Aot::Fault::ExclStore) s.id = access_id;
        trap_records.push_back(s);
    }
    void EmitFastmemLoadFallback(u32 trap_off, const Reg64& va, s32 disp, int bytes, bool dst_is_xmm, int dst_idx) {
        RecordFault(trap_off, dst_is_xmm ? NxCpu::Aot::Fault::LoadXmm : NxCpu::Aot::Fault::LoadGpr, bytes, va.getIdx(),
                    dst_idx, disp, 0);
    }
    u32 ReservationSize(int bytes) const {
        return static_cast<u32>(bytes) | (fn.publish_exclusives ? kExclusivePublished : 0);
    }
    // Puts va in the slot of the core before the exclusive load reads: clobbers tmp and own
    void PublishReservation(const Reg64& va, const Reg64& tmp, const Reg64& own) {
        c.mov(own, qword[r15 + kStExclOwn]);
        c.mov(tmp, va);
        c.xchg(qword[own], tmp);
    }
    // The lock of the monitor, shared with Dynarmic. Clobbers rax.
    void LockMonitor() {
        Label retry, held, taken;
        c.mov(rax, qword[r15 + kStExclLock]);
        c.L(retry);
        c.lock();
        c.bts(dword[rax], 0);
        c.jnc(taken);
        c.L(held);
        c.pause();
        c.test(dword[rax], 1);
        c.jnz(held);
        c.jmp(retry);
        c.L(taken);
    }
    void UnlockMonitor() {
        c.mov(rax, qword[r15 + kStExclLock]);
        c.mov(dword[rax], 0);
    }
    // Ends the reservations of va, under the lock. Clobbers rax.
    void EndReservations(const Reg64& va) {
        c.mov(rax, qword[r15 + kStExclSlots]);
        for (u32 core = 0; core < kExclusiveSlots; ++core) {
            Label other;
            c.cmp(qword[rax + 8 * core], va);
            c.jne(other);
            c.mov(qword[rax + 8 * core], -1);
            c.L(other);
        }
    }
    // lock cmpxchg [va], val with rax = expected
    void EmitFastmemExclusiveFallback(u32 trap_off, const Reg64& va, int bytes, int val_idx) {
        RecordFault(trap_off, NxCpu::Aot::Fault::ExclStore, bytes, va.getIdx(), val_idx, 0, 0);
    }
    // src_kind: 0 = GPR(src_idx), 1 = XMM(src_idx), 2 = XMM lane 1(src_idx), 3 = imm32(src_imm), 4 = XMM lane(src_idx, byte_off=src_imm)
    void EmitFastmemStoreFallback(u32 trap_off, const Reg64& va, s32 disp, int bytes, int src_kind, int src_idx, u64 src_imm) {
        static constexpr u8 kKinds[5] = {NxCpu::Aot::Fault::StoreGpr, NxCpu::Aot::Fault::StoreXmm,
                                         NxCpu::Aot::Fault::StoreXmmHi, NxCpu::Aot::Fault::StoreImm,
                                         NxCpu::Aot::Fault::StoreXmmLane};
        RecordFault(trap_off, kKinds[src_kind], bytes, va.getIdx(), src_idx, disp, static_cast<u32>(src_imm));
    }

    bool WantsCheck(u32 id) const {
        return checks != nullptr && opts.fastmem_traps &&
               (checks->all || std::find(checks->ids.begin(), checks->ids.end(), id) != checks->ids.end());
    }

    void BeginAccess(const InstRec& i, u32 op) {
        access_id = 0;
        switch (static_cast<Op>(i.opcode)) {
        case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64:
        case Op::A64ReadMemory128: case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32:
        case Op::A64WriteMemory64: case Op::A64WriteMemory128:
            access_id = NxCpu::Aot::Fault::SiteId(cur_block_pc - (checks ? checks->module_base : 0), op);
            if (WantsCheck(access_id)) access_id |= NxCpu::Aot::Fault::kSiteChecked;
            access_write = static_cast<Op>(i.opcode) >= Op::A64WriteMemory8;
            break;
        default:
            break;
        }
    }

    // CF = the page of [va + disp] is held by the GPU. Keeps va, clobbers page and map.
    void TestHeldPage(const Reg64& va, s32 disp, bool write, const Reg64& page, const Reg64& map) {
        Label absent;
        c.lea(page, ptr[va + disp]);
        c.shr(page, 12);
        c.cmp(page, qword[r15 + kStHeldCount]);
        c.jae(absent);  // CF = 0
        c.mov(map, qword[r15 + (write ? kStHeldWriteBits : kStHeldBits)]);
        c.bt(qword[map], page);
        c.L(absent);
    }

    // The thunk redoes the access at its return address, then returns after that access. Host
    // flags hold no value across a guest access.
    void EmitAccessCheck(const Reg64& va, s32 disp) {
        Label direct;
        c.mov(qword[r15 + kStCheckSave], rax);
        c.mov(qword[r15 + kStCheckSave + 8], rcx);
        TestHeldPage(va, disp, access_write, rax, rcx);
        c.mov(rcx, qword[r15 + kStCheckSave + 8]);
        c.mov(rax, qword[r15 + kStCheckSave]);
        c.jnc(direct);
        c.call(qword[r15 + kStCheckedAccess]);
        c.L(direct);
        checked_off = static_cast<u32>(c.getSize());
    }

    Address Mem(const Reg64& va, int size_bits, s32 disp = 0) {
        ++trap_sites;
        if (access_id & NxCpu::Aot::Fault::kSiteChecked) EmitAccessCheck(va, disp);
        const RegExp addr = disp != 0 ? (r14 + va + disp) : (r14 + va);
        switch (size_bits) {
        case 8: return byte[addr];
        case 16: return word[addr];
        case 32: return dword[addr];
        case 64: return qword[addr];
        default: return xword[addr];
        }
    }

    // Resolve memory operand (base register + optional folded disp32 from Add64/Sub64 or shared 4KB page base)
    std::pair<Reg64, s32> MemOperand(const InstRec& i, int bytes = 0, bool is_write = false) {
        if (i.args[1].kind == 1) {
            const u32 ref = Ref(i, 1);
            if (ref >= base && ref < base + addr_fold.size()) {
                const AddrFold& af = addr_fold[ref - base];
                if (af.base_ref != ~0u && CanFoldMem(i, af.disp, bytes, is_write)) {
                    return {ValGpr(af.base_ref), af.disp};
                }
            }
        } else if (i.args[1].kind == 2 && page_base_val != 0) {
            const u64 addr = Imm(i, 1);
            if ((addr & ~0xFFFull) == page_base_val) {
                const s32 disp = static_cast<s32>(addr & 0xFFFull);
                if (CanFoldMem(i, disp, bytes, is_write)) {
                    return {GetPageBaseReg(), disp};
                }
            }
        }
        return {ArgGpr(i, 1), 0};
    }

    static bool CanFoldMem(const InstRec& i, s32 disp, int bytes, bool is_write) {
        if (!is_write || (i.flags & InstWriteTrackSkip)) {
            return true;
        }
        const auto ok32 = [](s64 v) { return v >= INT32_MIN && v <= INT32_MAX; };
        if (i.flags & InstWriteTrackGroup) {
            return ok32(s64(disp) + i.wt_first) && ok32(s64(disp) + i.wt_last);
        }
        return ok32(s64(disp) + (bytes > 0 ? bytes - 1 : 0));
    }

    // Clobbers page and tmp. map remains live across grouped stores.
    void MarkDirtyPage(const Reg64& page, const Reg64& map, const Reg64& tmp) {
        Label outside;
        c.cmp(page, qword[r15 + kStWtPages]);
        c.jae(outside, CodeGenerator::T_NEAR);
        c.mov(byte[map + page], 1);
        for (size_t off : {offsetof(AotGuestState, wt_l2_offset), offsetof(AotGuestState, wt_l1_offset)}) {
            Label next;
            c.shr(page, 9);
            c.mov(tmp.cvt32(), dword[r15 + off]);
            c.test(tmp.cvt32(), tmp.cvt32());
            c.jz(next);
            c.add(tmp, page);
            c.mov(byte[map + tmp], 1);
            c.L(next);
        }
        c.L(outside);
    }

    void MarkDirtyPageCold(const Reg64& page, const Reg64& map) {
        if (wt_cold_count >= 2) {
            const bool save_rax = (page != rax);
            const bool save_rcx = (map != rcx);
            if (save_rax) c.push(rax);
            if (save_rcx) c.push(rcx);
            if (page == rcx && map == rax) {
                c.xchg(rax, rcx);
            } else if (page == rcx) {
                c.mov(rax, rcx);
                if (map != rcx) c.mov(rcx, map);
            } else {
                if (map != rcx) c.mov(rcx, map);
                if (page != rax) c.mov(rax, page);
            }
            c.call(wt_mark_thunk);
            if (save_rcx) c.pop(rcx);
            if (save_rax) c.pop(rax);
            return;
        }
        const Reg64 tmp = page != rax && map != rax ? rax : page != rcx && map != rcx ? rcx : rdx;
        c.push(tmp);
        MarkDirtyPage(page, map, tmp);
        c.pop(tmp);
    }

    // span: the byte at `offset` ends a write that starts up to 256 bytes before, maybe on the previous page
    void WriteTrackWithMap(const Reg64& va, s32 offset, const Reg64& page, const Reg64& map, s32 span = 0) {
        const auto address = [this, va, page](s32 off) { off != 0 ? c.lea(page, ptr[va + off]) : c.mov(page, va); };
        address(offset);
        if (span > 0) {
            // It starts there only if fewer than `span` bytes of this page come before the last one
            Label cross, resume;
            c.test(page.cvt32(), 0x1000 - std::bit_ceil(static_cast<u32>(span)));
            c.jz(cross, CodeGenerator::T_NEAR);
            c.L(resume);
            ++wt_cold_count;
            deferred.push_back([this, address, offset, span, page, map, cross, resume]() mutable {
                Label done;
                c.L(cross);
                address(offset - span);
                c.shr(page, 12);
                c.cmp(page, qword[r15 + kStWtPages]);
                c.jae(done);
                c.cmp(byte[map + page], 0);
                c.jne(done);
                MarkDirtyPageCold(page, map);
                c.L(done);
                address(offset);
                c.jmp(resume, CodeGenerator::T_NEAR);
            });
        }
        c.shr(page, 12);
        Label cold, back;
        // MemFallback redoes a store outside the address space, whose page is outside the map. The test
        // reads whatever is there, or faults and goes on. Only MarkDirtyPage writes, and it checks first.
        if (!opts.fastmem_traps) {
            c.cmp(page, qword[r15 + kStWtPages]);
            c.jae(back, CodeGenerator::T_NEAR);
        }
        const u32 test_off = static_cast<u32>(c.getSize());
        c.cmp(byte[map + page], 0);
        c.je(cold, CodeGenerator::T_NEAR);
        c.L(back);
        if (opts.fastmem_traps) {
            NxCpu::Aot::Fault::Site site;
            site.kind = NxCpu::Aot::Fault::RetryCopy;
            site.host_offset = test_off;
            site.resume_offset = static_cast<u32>(c.getSize());
            trap_records.push_back(site);
        }
        // A dirty-page miss needs two scratch registers, not a host call and a
        // full volatile register save. The page register is dead after the test.
        ++wt_cold_count;
        deferred.push_back([this, page, map, cold, back]() mutable {
            c.L(cold);
            MarkDirtyPageCold(page, map);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    void StoreTracked(const InstRec& i, const Reg64& va, int bytes, s32 disp = 0, int status_reg = -1) {
        if (opts.hw_write_track || (i.flags & InstWriteTrackSkip)) {
            return;
        }
        const Reg64 page = ScratchGpr();
        const Reg64 map = wt_map_reg >= 0 ? R(wt_map_reg) : ScratchGpr();
        // Allocation can spill a live value. Both STXR outcomes must execute the spill.
        Label skip;
        if (status_reg >= 0) {
            c.test(R(status_reg).cvt32(), R(status_reg).cvt32());
            c.jnz(skip, CodeGenerator::T_NEAR);
        }
        if (wt_map_reg < 0) c.mov(map, qword[r15 + kStWtMap]);
        const bool group = (i.flags & InstWriteTrackGroup) != 0;
        const s32 first = group ? i.wt_first : 0;
        const s32 last_byte = group ? i.wt_last : bytes - 1;
        const s32 span = last_byte - first;
        const bool pow2_aligned_disp = !group && (bytes == 2 || bytes == 4 || bytes == 8 || bytes == 16) &&
                                       (((disp + first) & (bytes - 1)) == 0);
        if (pow2_aligned_disp) {
            WriteTrackWithMap(va, disp, page, map);
            // Aligned accesses never cross a page boundary
            Label cross, resume;
            c.test(va.cvt8(), static_cast<u32>(bytes - 1));
            c.jnz(cross, CodeGenerator::T_NEAR);
            c.L(resume);
            ++wt_cold_count;
            deferred.push_back([this, va, last = disp + last_byte, page, map, cross, resume]() mutable {
                c.L(cross);
                last != 0 ? c.lea(page, ptr[va + last]) : c.mov(page, va);
                c.shr(page, 12);
                c.cmp(page, qword[r15 + kStWtPages]);
                c.jae(resume, CodeGenerator::T_NEAR);
                c.cmp(byte[map + page], 0);
                c.jne(resume, CodeGenerator::T_NEAR);
                MarkDirtyPageCold(page, map);
                c.jmp(resume, CodeGenerator::T_NEAR);
            });
        } else if (span > 0 && span <= 256) {
            WriteTrackWithMap(va, disp + last_byte, page, map, span);
        } else {
            // A wide group is often on two pages
            WriteTrackWithMap(va, disp + first, page, map);
            if (span != 0) WriteTrackWithMap(va, disp + last_byte, page, map);
        }
        if (status_reg >= 0) c.L(skip);
    }

    // ---- invalid float operations (aot_x64_nan.cpp) ------------------------------------------------------
    enum class FloatTrap : u8 {
        None,
        Operands,  // made of adds, products, divisions and roots
        Convert,   // to an integer
        Compare,   // signals on a quiet NaN too
    };
    static FloatTrap FloatTrapOf(const InstRec& i);
    static bool IsNanConstant(u64 bits, bool wide) {
        return wide ? FpHelper::IsNan<u64>(bits) : FpHelper::IsNan<u32>(static_cast<u32>(bits));
    }
    u32 FloatSite(u32 g) const { return NxCpu::Aot::Fault::SiteId(cur_block_pc - (checks ? checks->module_base : 0), Pos(g)); }
    // An operation that keeps being invalid: tested first, and done with the exception masked
    bool FloatChecked(u32 g) const { return opts.FloatTraps() && FloatTrapOf(I(g)) != FloatTrap::None && WantsCheck(FloatSite(g)); }
    void RecordFloat(u32 g, size_t begin);
    void EmitFloatTest(u32 g);
    void EmitFloatTestEnd();
    void MaskInvalid(bool mask);
    // Has EmitFloatTest found the operation suspicious?
    void JumpIfMasked(Label& cold) {
        c.test(byte[r15 + offsetof(AotGuestState, pad_tail)], NxCpu::Aot::Fault::kMxcsrInvalidMask);
        c.jnz(cold, CodeGenerator::T_NEAR);
    }
    std::vector<bool> quiet_compare;  // tested by EmitFloatTest: must not signal

    // ---- floating point NaN fixup ---------------------------------------------------------------------
    // A chain of operations done again by cold code (aot_x64_nan.cpp)
    struct NanReplay {
        struct Place {
            enum Kind : u8 { None, Constant, Step, Xmm, XmmHigh, Gpr, Slot, Slot64 } kind = None;
            s16 index = 0;
            u64 imm = 0;
        };
        struct Step {
            u32 inst = 0;
            std::array<Place, 3> args{};
            Place home;  // where its result is still live
        };
        std::vector<Step> steps;
        std::vector<std::pair<int, u32>> guest;  // step, the instruction that writes it to a guest Q register
        std::function<void()> again;  // emits the operation that checks, if one does
    };
    std::array<Label, 2> nan_lanes_thunk;
    std::array<bool, 2> needs_nan_lanes{};
    Label nan_fma_thunk;
    bool needs_nan_fma = false;
    void PlanNanChecks(std::vector<std::vector<u32>>& users);
    void EmitLanes(const InstRec& i, const Xmm& d, const Xmm& a, const Xmm& b);
    std::shared_ptr<NanReplay> PrepareNanReplay(u32 g, std::function<void()> again);
    void EmitNanReplay(const NanReplay& replay);
    void FinishNanCheck(u32 g);
    void EmitNanLanesThunk(bool wide);
    void EmitNanFmaThunk();
    void ColdNan(Label& cold, const std::shared_ptr<NanReplay>& replay) {
        c.L(cold);
        if (replay) EmitNanReplay(*replay);
    }

    // Called with the result (and operands) still in their registers. again: emits the operation
    void NanFixScalar(u32 g, const Xmm& r, bool wide, int nops, std::function<void()> again) {
        const bool tested = FloatChecked(g);
        if (opts.FloatTraps() ? !tested : nan_covered[Pos(g)]) return;
        const InstRec& i = I(g);
        Label cold, back;
        const auto look = [this, r, wide] { wide ? c.vucomisd(r, r) : c.vucomiss(r, r); };
        if (tested) {
            JumpIfMasked(cold);
        } else {
            look();
            c.jp(cold, CodeGenerator::T_NEAR);
        }
        c.L(back);
        // operands: keep their current locations
        struct Operand {
            int kind;  // 0 xmm, 1 gpr, 2 immediate, 3 spill slot, 4 xmm high lane
            int reg;
            u64 imm;
        };
        std::vector<Operand> ops;
        for (int k = 0; k < nops; ++k) {
            if (i.args[k].kind == 1) {
                const Loc& l = L(Ref(i, k));
                if (l.xmm >= 0) {
                    ops.push_back({l.xmm_lane == 1 ? 4 : 0, l.xmm, 0});
                } else if (l.gpr >= 0) {
                    ops.push_back({1, l.gpr, 0});
                } else if (l.slot >= 0) {
                    ops.push_back({3, l.slot, 0});
                } else {
                    ops.push_back({2, 0, 0});
                }
            } else {
                ops.push_back({2, 0, i.args[k].imm});
            }
        }
        const SaveSet s = LiveVolatile();
        const int ridx = r.getIdx();
        const u64 info = (wide ? 64 : 32) | (nops == 3 ? kNanThree : 0);
        ++fp_cold_count;
        deferred.push_back([this, s, ops, ridx, info, cold, back, tested, look, replay = PrepareNanReplay(g, std::move(again))]() mutable {
            ColdNan(cold, replay);
            if (tested) {
                look();
                c.jnp(back, CodeGenerator::T_NEAR);
            }
            const int cold_sub = ColdSub();
            c.sub(rsp, cold_sub);
            if (fp_cold_count >= 2) c.call(cold_save_thunk);
            else Save(s);
            // registers first, then the operands that go through rax (it may hold one of them)
            for (int pass = 0; pass < 2; ++pass) {
                for (size_t k = 0; k < 3; ++k) {
                    const Address slot = qword[rsp + kNanBuf + 16 * static_cast<int>(k)];
                    const int kind = k < ops.size() ? ops[k].kind : 2;
                    if (pass == 0) {
                        if (kind == 0) c.vmovq(slot, X(ops[k].reg));
                        if (kind == 1) c.mov(slot, R(ops[k].reg));
                        continue;
                    }
                    switch (kind) {
                    case 2: c.mov(rax, k < ops.size() ? ops[k].imm : 0); break;
                    case 3: c.mov(rax, qword[rsp + cold_sub + 16 * ops[k].reg]); break;
                    case 4: c.vpextrq(rax, X(ops[k].reg), 1); break;
                    default: continue;
                    }
                    c.mov(slot, rax);
                }
            }
            c.vmovq(qword[rsp + kNanBuf + 48], X(ridx));
            c.mov(rcx, qword[rsp + kNanBuf]);
            c.mov(rdx, qword[rsp + kNanBuf + 16]);
            c.mov(r8, qword[rsp + kNanBuf + 32]);
            c.mov(r9, qword[rsp + kNanBuf + 48]);
            c.mov(qword[rsp + kArg5], static_cast<u32>(info));
            c.call(qword[r15 + kStNan]);
            c.mov(qword[rsp + kNanBuf + 48], rax);
            if (fp_cold_count >= 2) c.call(cold_restore_thunk);
            else Restore(s);
            if ((info & 64) != 0) {
                c.vmovq(X(ridx), qword[rsp + kNanBuf + 48]);
            } else {
                c.vmovd(X(ridx), dword[rsp + kNanBuf + 48]);
            }
            c.add(rsp, cold_sub);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    // Cold call to the shared FP helper (aot_fp_helpers.h) in buffer mode. ops: XMM register
    // indices of the operands (-2: zero vector). res_kind: 0 xmm 128 bits, 1 xmm low 32, 2 xmm
    // low 64, 3 gpr 64. Call with the registers as they are at the jump to cold.
    void FpCold(Label cold, Label back, std::vector<int> ops, int ridx, int res_kind, u64 info,
                std::shared_ptr<NanReplay> replay = nullptr) {
        const SaveSet s = LiveVolatile();
        ++fp_cold_count;
        deferred.push_back([this, s, ops, ridx, res_kind, info, cold, back, replay = std::move(replay)]() mutable {
            ColdNan(cold, replay);
            const int cold_sub = ColdSub();
            c.sub(rsp, cold_sub);
            if (fp_cold_count >= 2) c.call(cold_save_thunk);
            else Save(s);
            for (int k = 0; k < 3; ++k) {
                const int x = k < static_cast<int>(ops.size()) ? ops[k] : -2;
                if (x >= 0) {
                    c.vmovups(ptr[rsp + kNanBuf + 16 * k], X(x));
                } else {
                    c.mov(qword[rsp + kNanBuf + 16 * k], 0);
                    c.mov(qword[rsp + kNanBuf + 16 * k + 8], 0);
                }
            }
            if (info & FpHelper::kHostResult) c.vmovups(ptr[rsp + kNanBuf + 48], X(ridx));
            c.lea(rcx, ptr[rsp + kNanBuf]);
            c.xor_(edx, edx);
            c.xor_(r8d, r8d);
            c.xor_(r9d, r9d);
            c.mov(qword[rsp + kArg5], static_cast<u32>(info));
            c.call(qword[r15 + kStNan]);
            if (fp_cold_count >= 2) c.call(cold_restore_thunk);
            else Restore(s);
            switch (res_kind) {
            case 0: c.vmovups(X(ridx), ptr[rsp + kNanBuf + 48]); break;
            case 1: c.vmovd(X(ridx), dword[rsp + kNanBuf + 48]); break;
            case 2: c.vmovq(X(ridx), qword[rsp + kNanBuf + 48]); break;
            default: c.mov(R(ridx), qword[rsp + kNanBuf + 48]); break;
            }
            c.add(rsp, cold_sub);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    static u64 IrOpInfo(u16 opcode) {
        return static_cast<u64>(FpHelper::kIrOp) << FpHelper::kOpShift | static_cast<u64>(opcode) << FpHelper::kIrOpShift;
    }

    // An operand of an IR operation run by FpHelper::RunIrOp: its bytes go at off in the buffer
    struct IrArg {
        enum Kind : u8 { kXmm128, kXmm64, kGpr, kImm } kind;
        int reg = -1;
        u64 imm = 0;
        int off = 0;
    };

    // Cold call that runs an IR operation in C++ (aot_op_helpers.cpp). The buffer starts zeroed,
    // the guest state follows the result at +64. res_kind: 0 xmm 128 bits, 2 xmm low 64, 3 gpr,
    // -1 none. Call with the registers as they are at the jump to cold.
    void IrCold(Label cold, Label back, std::vector<IrArg> args, int ridx, int res_kind, u64 info) {
        const SaveSet s = LiveVolatile();
        ++fp_cold_count;
        deferred.push_back([this, s, args, ridx, res_kind, info, cold, back]() mutable {
            c.L(cold);
            const int cold_sub = ColdSub();
            c.sub(rsp, cold_sub);
            if (fp_cold_count >= 2) c.call(cold_save_thunk);
            else Save(s);
            for (int k = 0; k < 8; ++k) c.mov(qword[rsp + kNanBuf + 8 * k], 0);
            for (const IrArg& a : args) {
                const Address at = ptr[rsp + kNanBuf + a.off];
                switch (a.kind) {
                case IrArg::kXmm128: c.vmovups(at, X(a.reg)); break;
                case IrArg::kXmm64: c.vmovq(at, X(a.reg)); break;
                case IrArg::kGpr: c.mov(at, R(a.reg)); break;
                default: break;
                }
            }
            // rax last: it may hold an operand
            for (const IrArg& a : args) {
                if (a.kind != IrArg::kImm) continue;
                const s64 v = static_cast<s64>(a.imm);
                if (v >= INT32_MIN && v <= INT32_MAX) {
                    c.mov(qword[rsp + kNanBuf + a.off], static_cast<u32>(v));
                } else {
                    c.mov(rax, a.imm);
                    c.mov(qword[rsp + kNanBuf + a.off], rax);
                }
            }
            c.mov(qword[rsp + kNanBuf + 64], r15);
            c.lea(rcx, ptr[rsp + kNanBuf]);
            c.xor_(edx, edx);
            c.xor_(r8d, r8d);
            c.xor_(r9d, r9d);
            c.mov(qword[rsp + kArg5], static_cast<u32>(info));
            c.call(qword[r15 + kStNan]);
            if (fp_cold_count >= 2) c.call(cold_restore_thunk);
            else Restore(s);
            switch (res_kind) {
            case 0: c.vmovups(X(ridx), ptr[rsp + kNanBuf + 48]); break;
            case 2: c.vmovq(X(ridx), qword[rsp + kNanBuf + 48]); break;
            case 3: c.mov(R(ridx), qword[rsp + kNanBuf + 48]); break;
            default: break;
            }
            c.add(rsp, cold_sub);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    // r = a op b has a NaN lane. x86 takes the first NaN operand like ARM, and differs in two ways:
    // the NaN an operation makes itself is negative, and a signalling b does not win over a quiet a.
    // Guests keep NaNs in unused lanes, so the first is fixed here and only the second needs the
    // helper: falls through with every register as it was, except t.
    void FixTwoOperandNaNs(const Xmm& r, const Xmm& t, const Xmm& a, const Xmm& b, bool wide, const Label& back) {
        const auto unordered = [&](const Xmm& out, const Xmm& x, const Xmm& y) {
            wide ? c.vcmpunordpd(out, x, y) : c.vcmpunordps(out, x, y);
        };
        int free_xmm = 0;
        while (free_xmm == r.getIdx() || free_xmm == t.getIdx() || free_xmm == a.getIdx() || free_xmm == b.getIdx()) ++free_xmm;
        const Xmm u = X(free_xmm);
        Label helper;
        c.sub(rsp, 16);
        c.vmovups(ptr[rsp], u);
        if (a.getIdx() != b.getIdx()) {
            unordered(u, a, a);
            unordered(t, b, b);
            c.vandnps(t, b, t);  // the quiet bit of a signalling NaN is clear
            wide ? c.vpsllq(t, t, 12) : c.vpslld(t, t, 9);
            c.vandps(u, u, t);
            wide ? c.vtestpd(u, u) : c.vtestps(u, u);
            c.jnz(helper);
        }
        unordered(u, a, b);
        unordered(t, r, r);
        c.vandnps(u, u, t);  // lanes where the operation made the NaN
        wide ? c.vpsllq(u, u, 63) : c.vpslld(u, u, 31);
        c.vxorps(r, r, u);
        c.vmovups(u, ptr[rsp]);
        c.add(rsp, 16);
        c.jmp(back, CodeGenerator::T_NEAR);
        c.L(helper);
        c.vmovups(u, ptr[rsp]);
        c.add(rsp, 16);
    }

    // Capture the actual operands, including scratch copies of spilled
    // values. Looking up the SSA location later can substitute the x86
    // NaN result for an input and incorrectly preserve its sign.
    void NanFixVectorRegs(u32 g, const Xmm& r, bool wide, std::vector<int> ops, std::function<void()> again) {
        const bool tested = FloatChecked(g);
        if (opts.FloatTraps() ? !tested : nan_covered[Pos(g)]) return;
        const Xmm t = ScratchXmm();
        const int tidx = t.getIdx();
        Label cold, back;
        const auto look = [this, r, t, wide] {
            wide ? c.vcmpunordpd(t, r, r) : c.vcmpunordps(t, r, r);
            c.vptest(t, t);
        };
        if (tested) {
            JumpIfMasked(cold);
        } else {
            look();
            c.jnz(cold, CodeGenerator::T_NEAR);
        }
        c.L(back);
        const SaveSet s = LiveVolatile();
        const int ridx = r.getIdx();
        const u64 info = kNanVec | (wide ? 64 : 32) | (ops.size() == 3 ? kNanThree : 0);
        ++fp_cold_count;
        deferred.push_back([this, s, ops, ridx, tidx, wide, info, cold, back, tested, look, replay = PrepareNanReplay(g, std::move(again))]() mutable {
            ColdNan(cold, replay);
            if (tested) {
                look();
                c.jz(back, CodeGenerator::T_NEAR);
            }
            if (ops.size() == 2) FixTwoOperandNaNs(X(ridx), X(tidx), X(ops[0]), X(ops[1]), wide, back);
            const int cold_sub = ColdSub();
            c.sub(rsp, cold_sub);
            if (fp_cold_count >= 2) c.call(cold_save_thunk);
            else Save(s);
            for (int k = 0; k < 3; ++k) {
                c.vmovups(ptr[rsp + kNanBuf + 16 * k], X(k < static_cast<int>(ops.size()) ? ops[k] : ops[0]));
            }
            c.vmovups(ptr[rsp + kNanBuf + 48], X(ridx));
            c.lea(rcx, ptr[rsp + kNanBuf]);
            c.xor_(edx, edx);
            c.xor_(r8d, r8d);
            c.xor_(r9d, r9d);
            c.mov(qword[rsp + kArg5], static_cast<u32>(info));
            c.call(qword[r15 + kStNan]);
            if (fp_cold_count >= 2) c.call(cold_restore_thunk);
            else Restore(s);
            c.vmovups(X(ridx), ptr[rsp + kNanBuf + 48]);
            c.add(rsp, cold_sub);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    // ---- analysis ------------------------------------------------------------------------------------------
    struct ScratchNeed {
        int gpr = 3, xmm = 4;                            // for its instructions
        std::array<int, 4> gpr_spills{}, xmm_spills{};  // cost with 3 to 6 of them, with 4 to 7
    };
    ScratchNeed NeedOf(const BlockRec& b) const;
    void ChoosePins();
    bool HleMemcpyEligible(bool& out_is_memmove);
    bool HleMemsetEligible();
    HleKind DetectExtraHle();
    void EmitByteLoop(ByteLoop loop);
    void TrackHleWrites(bool partial);
    void RecordHleAccess(const Label& generic);
    void RecordHleBlock(NxCpu::Aot::Fault::Kind kind, const Label& generic);
    void EmitHleHeldTest(NxCpu::Aot::Fault::Kind kind, const Label& generic);
    void BindHleBlock(size_t first, Label& finish);
    void EmitHleMemcpy(Label& generic, bool is_memmove);
    void EmitHleMemset(Label& generic);
    void EmitHleStrlen(Label& generic);
    void EmitHleStrnlen(Label& generic);
    void EmitHleStrchr(Label& generic);
    void EmitHleMemchr(Label& generic);
    void EmitHleMemcmp(Label& generic, bool sext64);
    void EmitHleStrcmp(Label& generic, bool sext64);
    void EmitHleStrncmp(Label& generic, bool sext64);
    void EmitHleCrc32(Label& generic, HleKind kind);
    void EmitHleMath(Label& generic, HleKind kind);
    void EmitHleLz4(Label& generic);
    void EmitHleMutexLock(Label& generic);
    void EmitHleMutexUnlock(Label& generic);
    void EmitHleTicksToNs(Label& generic);
    void EmitHleTickSeconds(Label& generic);
    void FlowFlags();
    void PrepareBlock(size_t bi);

    // Guest state written on the way out of a block (aot_x64_edges.cpp)
    struct EdgeWrites {
        struct Place {
            enum Kind : u8 { Constant, Gpr, Xmm, XmmHigh, Slot } kind = Constant;
            s16 index = 0;
            int bits = 128;  // the others are zero
            u64 imm = 0;
        };
        struct Set {
            u16 op = 0;
            int offset = 0;
            u32 needed = 0;  // by which successors, one bit each
            Place from;
        };
        std::vector<Set> sets;
        u16 flags = 0;  // the operation to do again for them, 0: none
        u32 flags_needed = 0;
        bool flags_live = false;  // the host flags are those of the operation
        std::optional<u32> constant;  // the flags, instead of an operation
        bool arm[2]{};
        Place a, b;
        int free_gpr = -1, free_xmm = -1;
        bool Needs(int s) const {
            return ((flags || constant) && (flags_needed >> s & 1)) ||
                   std::ranges::any_of(sets, [s](const Set& set) { return (set.needed >> s & 1) != 0; });
        }
    };
    std::vector<std::pair<u32, u32>> edge_sets;  // instruction, successors that need it
    std::vector<bool> kept_for_edge;  // values that the end of the block reads for nothing else
    // A branch on conditional comparisons (CCMP): each one before the last leaves the block if its condition
    // fails, with the flags that the instructions after it make of that
    struct BranchStep {
        u32 at = 0;    // the comparison
        InstRec op;    // it, with the operands to compare
        u32 cond = 14, failed = 0;
    };
    InstRec fuse_term_op;  // fuse_term_src, with the operands that the branch compares
    std::vector<BranchStep> branch_steps;
    std::array<EdgeWrites::Place, 2> term_places;  // operands of the float comparison of the branch
    bool term_places_live = false;                 // and the host flags are those of comparing them in order
    bool BranchCompares(u32 g) const {
        return fuse_term_src == static_cast<s32>(g) || std::ranges::any_of(branch_steps, [g](const BranchStep& s) { return s.at == g; });
    }
    s32 edge_flags_op = -1;
    InstRec edge_flags_inst;  // it, with the operands that the end of the block compares
    u32 edge_flags_needed = 0;
    static const ArgRec& WrittenValue(const InstRec& set) { return set.args[set.opcode == O(Op::A64SetSP) ? 0 : 1]; }
    void PlanDirectResults();
    void PlanEdgeWrites(size_t bi);
    bool EdgeReads(u32 v) const;  // for one of the edge_sets, or the flags
    EdgeWrites::Place PlaceOf(const ArgRec& arg);
    std::shared_ptr<EdgeWrites> CaptureEdgeWrites(size_t bi, std::optional<u32> flags = {});
    void EmitBranchStep(size_t bi, const BranchStep& step);
    bool EmitEdgeSet(const EdgeWrites& w, const EdgeWrites::Set& set);
    void EmitEdgeWrites(const EdgeWrites* w, int s, bool poll, const std::function<void()>& pack);
    bool LowerInst(u32 g);
    bool LowerVectorOp(const InstRec& i, u32 g);  // aot_x64_vector.cpp
    static int VectorOpNeed(u16 opcode);
    static bool IsLowerVectorOp(u16 opcode);
    static bool IsPairedMinMax(u16 opcode, bool* lower = nullptr);
    void PairedMinMax(const InstRec& i, u32 g, int bytes, bool lower, void (CodeGenerator::*inst)(const Xmm&, const Xmm&, const Operand&));
    void SplitLanes(const Xmm& x, const Xmm& a, bool words, bool odd);
    void LoadBroadcast(const Xmm& x, u64 imm);
    void SetQcIfNonZero(std::function<void()> fix = {});
    void ResultToGpr(u32 g, const Xmm& d);
    void Terminal(size_t bi);
    void JumpTo(u64 pc, size_t bi);
    const Label& EdgeLabel(size_t src_bi, int dst_bi);
    void EmitEdgeJump(size_t src_bi, int dst_bi);
    int LoopPollEdge(size_t bi) const;
    void BeginLoopPoll();
    void EndLoopPoll(size_t end, int loop, CC cc, const Label* exit, std::function<void()> settle);
    bool BackEdge(size_t src_bi, int dst_bi) const;
    void EmitBranch(size_t bi, CC cc, Src src, const bool (&live)[2], const bool (&arm)[2], bool save);
    void CheckReturn(u64 expected, const Label* mismatch = nullptr);
    void AfterCall(const BlockRec& b, size_t bi, const AotCalleeSummary* callee = nullptr,
                   SkippedCallFlush skipped = {});

    bool TermReadsFlags(const BlockRec& b) const {
        if (opts.aapcs_abi) {
            const BlockKind bk = static_cast<BlockKind>(b.kind);
            if (bk == BlockKind::Call || bk == BlockKind::CallIndirect || bk == BlockKind::TailCall || bk == BlockKind::Return) {
                return false;
            }
        }
        return b.kind != static_cast<u32>(BlockKind::Jump) && b.kind != static_cast<u32>(BlockKind::CheckBit) &&
               b.kind != static_cast<u32>(BlockKind::Cond);
    }

    // After a call the callee may leave NZCV as it was: a continuation that reads it needs it
    bool CallContinuationReadsFlags(const BlockRec& b) const {
        const int t = BlockIndex(b.succ[0]);
        return t < 0 || t >= static_cast<int>(flags_live_in.size()) || flags_live_in[t] ||
               back_edge[2 * (&b - fn.blocks.data())];
    }

    int BlockIndex(u64 pc) const {
        return NxCpu::Aot::Cfg::Find(fn.blocks, pc);
    }

    // Forward scan of one block: fused flag consumers (block relative positions)
    struct Fusion {
        std::vector<s8> fused;
        std::vector<s32> src;
        bool term_fused = false;
        s32 term_src = -1;
        InstRec term_op;  // term_src, with the operands that the branch compares
        std::vector<BranchStep> steps;
        bool reads_before_write = false;  // packed flags read before the block writes them
        bool writes = false;
    };
    Fusion ScanFusion(const BlockRec& b) const;
    bool ReadBranchSteps(const BlockRec& b, u32 set, Fusion& f) const;
};

}  // namespace NxCpu::Aot::Internal::X64
#endif
