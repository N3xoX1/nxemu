#if defined(_M_X64) || defined(__x86_64__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
// C2.0 spike: own SSA backend. Emits x86-64 straight from the stitched Dynarmic IR with xbyak.
//
// Sized to compare with Cranelift, not to ship. What it does:
// - Register allocation across blocks for guest state: the most used guest GPRs (and SP) live in
//   host callee-saved registers for the whole function, the most used Q registers in xmm6-9.
//   They are loaded once at entry and after each guest call, and stored back at exits and before
//   calls only when a path may have changed them (forward data flow, as in the Cranelift lifter).
//   Other guest registers are read and written in GuestState, like Dynarmic does per block.
// - IR values are block local (Dynarmic IR is per block): a linear allocator per block with last
//   use positions, in-place reuse of dying operands, spills to the frame when out of registers.
// - Flags only when read: NZCV is packed and stored only when a later read or an exit can see it
//   (backward liveness over the blocks); a conditional branch or select right after a cmp / tst /
//   cmn re-emits the compare and uses the host flags (all 14 conditions after a cmp).
// - Scalar FP values stay in XMM registers when every producer and consumer allows it.
// - Same ABI as the Cranelift path: void(GuestState*, membase), host calling convention, calls
//   through state->slots, return address check, exits through state->exit, fastmem accesses,
//   write tracking with grouped checks, ARM NaN rules in a cold host helper.
// Unsupported opcodes reject the function and leave it to Dynarmic.
#include "aot_cfg.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>

#include "aot_ir_types.h"
#include "aot_fault_site.h"
#include "aot_fp_helpers.h"
#include "aot_ir_interp.h"
#include "dynarmic/ir/opcodes.h"

namespace NxCpu::Aot::Internal {
namespace {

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
constexpr int kStX = 0, kStSP = 248, kStPC = 256, kStNZCV = 264, kStExit = 268, kStLookup = 280,
              kStWtMap = 288, kStMark = 296, kStExclAddr = 304, kStExclValue = 312, kStTpidrro = 320, kStTpidr = 328, kStNan = 336, kStV = 352,
              kStHalt = 872, kStMemFallback = 880, kStMemCtx = 888,
              kStFlatDisp = 912, kStFlatLo = 920, kStFlatSpan = 928, kStArenaBase = 936,
              kStFastSvc = 944, kStSvcCtx = 952, kStCoreIndex = 960;

// Frame offsets inside cold helper stubs (after `sub rsp, cold_sub`, rsp % 16 == 0)
constexpr int kArg5 = 32;       // 5th helper argument
constexpr int kGprSave = 48;    // volatile GPRs around cold helper calls: 7 x 8 (48..103)
constexpr int kXmmSave = 112;   // xmm0-5: 6 x 16 (112..207)
constexpr int kNanBuf = 208;    // 4 x 16 operands for the NaN helper (208..271)
constexpr int kScratch = 272;   // 8 bytes (272..279)
constexpr int kColdSubZero = 280;    // from rsp%16==8 (zero-frame leaf) -> rsp%16==0
constexpr int kColdSubFramed = 288;  // from rsp%16==0 (framed function) -> rsp%16==0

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

enum class Src : u8 { None, Sub, Add, Logic };

bool IsPseudo(u16 o) {
    return o == O(Op::GetNZCVFromOp) || o == O(Op::GetCarryFromOp) || o == O(Op::GetOverflowFromOp);
}

bool IsFpScalar(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::FPAdd32: case Op::FPAdd64: case Op::FPSub32: case Op::FPSub64: case Op::FPMul32: case Op::FPMul64:
    case Op::FPDiv32: case Op::FPDiv64: case Op::FPMulAdd32: case Op::FPMulAdd64: case Op::FPMulSub32: case Op::FPMulSub64:
        return true;
    default:
        return false;
    }
}

int GuestGprOf(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64GetW: case Op::A64GetX: case Op::A64SetW: case Op::A64SetX:
        return static_cast<int>(i.args[0].imm);
    case Op::A64GetSP: case Op::A64SetSP:
        return 31;
    default:
        return -1;
    }
}

int GuestQOf(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64GetS: case Op::A64GetD: case Op::A64GetQ: case Op::A64SetS: case Op::A64SetD: case Op::A64SetQ:
        return static_cast<int>(i.args[0].imm);
    default:
        return -1;
    }
}

bool IsGuestWrite(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64SetW: case Op::A64SetX: case Op::A64SetSP: case Op::A64SetS: case Op::A64SetD: case Op::A64SetQ:
        return true;
    default:
        return false;
    }
}

// Bit of the guest register an instruction writes (as the lifter)
RegSet WrittenBit(const InstRec& i) {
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
    OwnCompiler(const FunctionIR& f, u8* buf, size_t size, AotCompilerOptions o = {}, bool host_entry_ = false)
        : fn(f), c(buf, size), opts(o), host_entry(host_entry_), buf_ptr(buf) {}

    std::string Run(size_t& entry_offset, size_t& code_size, u32& traps, u32& calls);
    bool hle_memcpy = false;
    std::vector<AotResumeSite> resumes;
    std::vector<RelocRec> TakeSlotRelocs() { return std::move(slot_relocs); }
    std::vector<NxCpu::Aot::Fault::Site> TakeTrapSites() { return std::move(trap_records); }

private:
    const FunctionIR& fn;
    Emitter c;
    AotCompilerOptions opts;
    bool host_entry;  // called from C++ (the test driver at 0x7f000000)
    u8* buf_ptr;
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
    struct XmmGprPin {
        int g_lo = -1;
        int g_hi = -1;  // >= 0 when paired (128-bit LDP/STP coalescing)
        int host_xmm = -1;
        bool written_lo = false;
        bool written_hi = false;
        bool skip_entry_lo = false;
        bool skip_entry_hi = false;
    };
    std::vector<LocalGprPin> local_gpr_pins;
    std::vector<XmmGprPin> xmm_gpr_pins;
    int wt_map_reg = -1;
    int wt_map_borrowed_global = -1;
    u32 gpr_local_pin_mask = 0;  // host GPRs holding local pins (must save if volatile)
    u32 xmm_local_pin_mask = 0;  // host XMMs holding XMM-backed GPR pins
    std::vector<u32> must_def_out;
    std::vector<u32> may_def_in, may_def_out;
    std::vector<u32> gpr_live_in;
    std::vector<bool> is_loop_header;
    bool per_exit_flush = false;       // flush exact masks at exits instead of a common epilogue
    bool needs_entry_prologue = false; // true when any local pin needs entry load or borrow save
    size_t cur_bi = 0;
    std::vector<bool> flags_live_in;
    std::vector<Label> labels, after_poll;
    std::vector<bool> poll_only;
    std::vector<int> block_of_pc_index;
    Label fn_entry, fn_self_entry, epi, epi_raw, tail_epi;
    Label wt_mark_thunk, cold_save_thunk, cold_restore_thunk;
    u32 wt_cold_count = 0, fp_cold_count = 0;
    bool has_calls = false;
    bool PinX8() const { return (opts.ToIrOptionFlags() & IrOptPinX8) != 0; }
    bool CallLiveness() const { return (opts.ToIrOptionFlags() & IrOptCallLiveness) != 0; }
    bool zero_frame = false;
    bool use_self_entry = false;
    int max_slots = 0;
    u32 trap_sites = 0;
    u32 call_sites = 0;
    std::vector<RelocRec> slot_relocs;
    std::vector<NxCpu::Aot::Fault::Site> trap_records;
    static constexpr s32 kSlotDispPlaceholder = 0x12345678;
    void RecordSlotReloc(u32 slot, s32 addend = 0) {
        slot_relocs.push_back(RelocRec{static_cast<u32>(c.getSize() - 4), slot, addend});
    }
    std::vector<size_t> sub_rsp_patches;  // offsets of `sub rsp, imm32` in prologues
    std::vector<size_t> return_patches;   // offsets of `add rsp, imm32` in inline Return blocks
    std::vector<size_t> tail_patches;     // offsets of `jmp tail_epi` in TailCall blocks
    std::vector<std::function<void()>> deferred;

    // block local
    const BlockRec* blk = nullptr;
    u32 base = 0;  // first inst index
    std::vector<Loc> loc;
    std::vector<int> last;       // last use position, block relative
    std::vector<bool> xmm_class; // U32/U64 value kept in an XMM register
    std::vector<bool> needed;    // pseudo op values that must be computed
    std::vector<bool> live_after;  // SetNZCV: flags read later
    std::vector<bool> alias_ok;  // GetX/GetQ of a pinned register may alias it
    std::vector<s8> fused;       // flag consumer -> 1 when it uses the host flags of a re-emitted compare
    std::vector<s32> fuse_src;   // consumer -> op instruction (global index)
    std::vector<std::vector<u32>> pseudo_of;  // op -> pseudo instructions to compute at the op
    struct AddrFold {
        u32 base_ref = ~0u;  // global index of base address value
        s32 disp = 0;        // signed byte displacement
    };
    std::vector<AddrFold> addr_fold;       // block-relative: Add64/Sub64 eligible for [r14+base+disp]
    std::vector<bool> addr_folded_only;    // block-relative: all uses are folded into memory ops
    std::vector<u8> zext_bits;             // block-relative: guaranteed zero-extended bit width (8/16/32/64)
    std::vector<u8> xmm_zext_bits;         // block-relative: guaranteed zero-extended XMM bit width (32/64/128)
    std::vector<bool> skip_xmm_zext;       // block-relative: ZeroExtendLongToQuad/VectorZeroUpper whose upper bits are unused
    std::vector<bool> is_zero_vec;         // block-relative: vector constant 0 (materialized via vxorps on demand)
    std::vector<s8> inplace_pin;           // block-relative: Add/Sub directly updating pinned guest GPR (same src/dst), else -1
    std::vector<s8> lea_pin;               // block-relative: Add/Sub computing directly into pinned guest GPR via LEA, else -1
    std::vector<s8> direct_pin_gpr;        // block-relative: Get/ReadMemory loading directly into pinned guest GPR, else -1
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
    struct FpMemFold {
        u32 load_ref = ~0u;
        s8 arg_idx = -1;
    };
    std::vector<FpMemFold> fp_mem_fold;    // block-relative: Fast-NaN FP op folding A64ReadMemory* directly
    std::vector<bool> realias_set;         // block-relative: A64SetX/W/SP/Q re-aliases its source value to the pinned host reg
    s32 checkbit_fused = -1;               // global index of TestBit/IsZero fused into CheckBit terminal
    s8 checkbit_mem_gpr = -1;              // unpinned guest GPR folded into CheckBit memory test
    bool checkbit_mem_wide = false;
    u32 checkbit_src_ref = ~0u;            // unwrapped source ref for CheckBit when wrapper skipped
    std::vector<s8> cmp_mem_arg0;          // block-relative: unpinned guest GPR folded as arg0 of CMP (Sub)
    std::vector<s8> cmp_mem_arg1;          // block-relative: unpinned guest GPR folded as arg1 of CMP (Sub)
    u64 page_base_val = 0;                 // shared 4KB constant page base for immediate loads/sets
    int page_base_first = -1, page_base_last = -1;
    int page_base_reg = -1;
    bool sink_term_nzcv = false;           // sink terminal NZCV packing to Cond terminal / single live successor edge
    bool sink_live0 = false, sink_live1 = false;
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
        const auto jt = JType(l);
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
    static CC FusedCC(Src s, u32 cond) {
        static const CC sub[14] = {kE, kNE, kAE, kB, kS, kNS, kO, kNO, kA, kBE, kGE, kL, kG, kLE};
        static const CC add[14] = {kE, kNE, kB, kAE, kS, kNS, kO, kNO, kNone, kNone, kGE, kL, kG, kLE};
        static const CC logic[14] = {kE, kNE, kNever, kAlways, kS, kNS, kNever, kAlways, kNever, kAlways, kGE, kL, kG, kLE};
        if (cond >= 14) {
            return kAlways;
        }
        switch (s) {
        case Src::Sub: return sub[cond];
        case Src::Add: return add[cond];
        case Src::Logic: return logic[cond];
        default: return kNone;
        }
    }

    // ---- register allocation ----------------------------------------------------------------------
    bool Owned(int r, bool xmm) const { return (xmm ? xmm_owner[r] : gpr_owner[r]) >= 0; }

    int Spill(bool xmm) {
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
            Fail("out of registers");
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

    int AllocGpr(int owner) {
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kFree) {
                gpr_owner[r] = owner;
                locked_gpr |= 1u << r;
                return r;
            }
        }
        const int r = Spill(false);
        gpr_owner[r] = owner;
        locked_gpr |= 1u << r;
        return r;
    }

    int AllocXmm(int owner) {
        for (int r = 0; r < 7; ++r) {
            if (xmm_owner[r] == kFree) {
                xmm_owner[r] = owner;
                locked_xmm |= 1u << r;
                return r;
            }
        }
        const int r = Spill(true);
        xmm_owner[r] = owner;
        locked_xmm |= 1u << r;
        return r;
    }

    Reg64 ScratchGpr() { return R(AllocGpr(kScratchOwner)); }
    Xmm ScratchXmm() { return X(AllocXmm(kScratchOwner)); }
    void EvictGpr(int r) {
        if (gpr_owner[r] < 0) return;
        const u32 v = static_cast<u32>(gpr_owner[r]);
        for (int nr : kFreeGpr) {
            if (nr != r && gpr_owner[nr] == kFree && !(locked_gpr & (1u << nr))) {
                c.mov(R(nr), R(r));
                gpr_owner[nr] = static_cast<int>(v);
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
            if (!l.alias) {
                locked_gpr |= 1u << l.gpr;
            }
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

    Xmm ValXmm(u32 v) {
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
            if (!l.alias) {
                locked_xmm |= 1u << l.xmm;
            }
            return X(l.xmm);
        }
        if (l.gpr >= 0) {
            const Xmm t = ScratchXmm();
            c.vmovq(t, R(l.gpr));
            return t;
        }
        const int r = AllocXmm(static_cast<int>(v));
        if (!xmm_class[v - base] && !(I(v).type & kU128)) {
            c.vmovq(X(r), qword[rsp + 16 * l.slot]);
            xmm_owner[r] = kScratchOwner;
            return X(r);
        }
        c.vmovups(X(r), ptr[rsp + 16 * l.slot]);
        free_slots.push_back(l.slot);
        l.slot = -1;
        l.xmm = static_cast<s8>(r);
        return X(r);
    }

    bool IsImm(const InstRec& i, int a) const { return i.args[a].kind == 2; }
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
    Xmm ArgXmm(const InstRec& i, int a) {
        if (IsImm(i, a)) {
            const Reg64 t = ScratchGpr();
            const Xmm x = ScratchXmm();
            c.mov(t, Imm(i, a));
            c.vmovq(x, t);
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

    // Result register. Reuses operand a's register when the operand dies here.
    Reg64 DefGpr(u32 g, int reuse_arg = -1) {
        const InstRec& i = I(g);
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
        }
        return R(r);
    }

    Xmm DefXmm(u32 g, int reuse_arg = -1) {
        const InstRec& i = I(g);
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
    void Save(SaveSet s) {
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
    }

    // ---- guest state -------------------------------------------------------------------------------
    static int GprOffset(int g) { return kStX + 8 * g; }  // 31 = sp

    void FlushAllPins() {
        for (const auto& [g, h] : kGlobalGprPins) {
            c.mov(qword[r15 + GprOffset(g)], R(h));
        }
        for (const auto& [q, h] : kGlobalXmmPins) {
            c.vmovups(ptr[r15 + kStV + 16 * q], X(h));
        }
    }
    void LoadAllPins() {
        for (const auto& [g, h] : kGlobalGprPins) {
            c.mov(R(h), qword[r15 + GprOffset(g)]);
        }
        for (const auto& [q, h] : kGlobalXmmPins) {
            c.vmovups(X(h), ptr[r15 + kStV + 16 * q]);
        }
    }
    bool HasLocalPins() const { return !local_gpr_pins.empty() || !xmm_gpr_pins.empty() || wt_map_reg >= 0; }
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
        for (const auto& p : local_gpr_pins) {
            if (p.borrowed_global >= 0) {
                c.mov(qword[r15 + GprOffset(p.borrowed_global)], R(p.host));
            }
            if (!p.skip_entry_load) {
                c.mov(R(p.host), qword[r15 + GprOffset(p.guest)]);
            }
        }
        for (const auto& p : xmm_gpr_pins) {
            EmitLoadXmmPin(p, !p.skip_entry_lo, p.g_hi >= 0 && !p.skip_entry_hi);
        }
        if (wt_map_reg >= 0) {
            if (wt_map_borrowed_global >= 0) {
                c.mov(qword[r15 + GprOffset(wt_map_borrowed_global)], R(wt_map_reg));
            }
            c.mov(R(wt_map_reg), qword[r15 + kStWtMap]);
        }
    }
    void ReloadLocalPins(int succ_bi = -1) {
        const u32 live_mask = (succ_bi >= 0 && static_cast<size_t>(succ_bi) < gpr_live_in.size()) ? gpr_live_in[succ_bi] : ~0u;
        for (const auto& p : local_gpr_pins) {
            if (p.borrowed_global >= 0) {
                c.mov(qword[r15 + GprOffset(p.borrowed_global)], R(p.host));
            }
            if ((p.written && !CallLiveness()) || ((live_mask >> p.guest) & 1u)) {
                c.mov(R(p.host), qword[r15 + GprOffset(p.guest)]);
            }
        }
        for (const auto& p : xmm_gpr_pins) {
            const bool lo = (p.written_lo && !CallLiveness()) || ((live_mask >> p.g_lo) & 1u);
            const bool hi = p.g_hi >= 0 && ((p.written_hi && !CallLiveness()) || ((live_mask >> p.g_hi) & 1u));
            EmitLoadXmmPin(p, lo, hi);
        }
        if (wt_map_reg >= 0) {
            if (wt_map_borrowed_global >= 0) {
                c.mov(qword[r15 + GprOffset(wt_map_borrowed_global)], R(wt_map_reg));
            }
            c.mov(R(wt_map_reg), qword[r15 + kStWtMap]);
        }
    }
    void FlushLocalPins(u32 mask = ~0u) {
        for (const auto& p : local_gpr_pins) {
            if (p.written && ((mask >> p.guest) & 1u)) {
                c.mov(qword[r15 + GprOffset(p.guest)], R(p.host));
            }
            if (p.borrowed_global >= 0) {
                c.mov(R(p.host), qword[r15 + GprOffset(p.borrowed_global)]);
            }
        }
        for (const auto& p : xmm_gpr_pins) {
            const bool lo = p.written_lo && ((mask >> p.g_lo) & 1u);
            const bool hi = p.g_hi >= 0 && p.written_hi && ((mask >> p.g_hi) & 1u);
            EmitFlushXmmPin(p, lo, hi);
        }
        if (wt_map_reg >= 0 && wt_map_borrowed_global >= 0) {
            c.mov(R(wt_map_reg), qword[r15 + GprOffset(wt_map_borrowed_global)]);
        }
    }
    int ColdSub() const { return zero_frame ? kColdSubZero : kColdSubFramed; }
    void SetExit(u32 reason) { c.mov(dword[r15 + kStExit], reason); }

    // ---- conditions ---------------------------------------------------------------------------------
    // Test of an ARM condition on the packed NZCV in GuestState
    CC PackedCond(u32 cond) {
        const Address nz = dword[r15 + kStNZCV];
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
            const Reg64 t = ScratchGpr();
            const Reg64 u = ScratchGpr();
            c.mov(t.cvt32(), nz);
            c.mov(u.cvt32(), t.cvt32());
            c.shr(u.cvt32(), 3);
            c.xor_(u.cvt32(), t.cvt32());  // bit 28 = N ^ V, bit 30 = Z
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
            const InstRec& op = I(opg);
            const bool w = (op.type & kU64) != 0;
            const Src s = SrcOf(op);
            if (s == Src::Logic) {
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
        return PackedCond(cond);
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
        default:
            return Src::None;
        }
    }

    // Packs live x86 RFLAGS into ARM NZCV (bits 31..28 = N,Z,C,V).
    // When dst == nullptr (block-edge sink), rax is guaranteed dead and used directly.
    void PackFlags(const Reg64* dst, bool sub, bool logic, bool store_nzcv = false) {
        const bool dst_is_rax = dst && dst->getIdx() == 0;
        const bool rax_live = dst != nullptr && !dst_is_rax && (gpr_owner[0] != kFree || (locked_gpr & 1u));
        int save_reg = -1;
        if (rax_live) {
            const Reg64 sv = ScratchGpr();
            save_reg = sv.getIdx();
            c.mov(sv, rax);
        }
        if (logic) {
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
            } else if (pi.opcode == O(Op::GetOverflowFromOp)) {
                const Reg64 d = R(AllocGpr(static_cast<int>(p)));
                L(p).gpr = static_cast<s8>(d.getIdx());
                L(p).defined = true;
                c.seto(d.cvt8());
            }
        }
        for (u32 p : pseudo_of[g - base]) {
            const InstRec& pi = I(p);
            if (pi.opcode != O(Op::GetNZCVFromOp)) {
                continue;
            }
            const Reg64 d = R(AllocGpr(static_cast<int>(p)));
            L(p).gpr = static_cast<s8>(d.getIdx());
            L(p).defined = true;
            PackFlags(&d, sub, logic, false);
        }
        for (u32 p : pseudo_of[g - base]) {
            const InstRec& pi = I(p);
            if (pi.opcode != O(Op::GetNZCVFromOp)) {
                const Reg64 d = R(L(p).gpr);
                c.movzx(d.cvt32(), d.cvt8());
            }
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
        trap_records.push_back(s);
    }
    void EmitFastmemLoadFallback(u32 trap_off, const Reg64& va, s32 disp, int bytes, bool dst_is_xmm, int dst_idx) {
        RecordFault(trap_off, dst_is_xmm ? NxCpu::Aot::Fault::LoadXmm : NxCpu::Aot::Fault::LoadGpr, bytes, va.getIdx(),
                    dst_idx, disp, 0);
    }
    // lock cmpxchg [va], val with rax = expected
    void EmitFastmemExclusiveFallback(u32 trap_off, const Reg64& va, int bytes, int val_idx) {
        RecordFault(trap_off, NxCpu::Aot::Fault::ExclStore, bytes, va.getIdx(), val_idx, 0, 0);
    }
    // src_kind: 0 = GPR(src_idx), 1 = XMM(src_idx), 2 = XMM lane 1(src_idx), 3 = imm32(src_imm)
    void EmitFastmemStoreFallback(u32 trap_off, const Reg64& va, s32 disp, int bytes, int src_kind, int src_idx, u64 src_imm) {
        static constexpr u8 kKinds[4] = {NxCpu::Aot::Fault::StoreGpr, NxCpu::Aot::Fault::StoreXmm,
                                         NxCpu::Aot::Fault::StoreXmmHi, NxCpu::Aot::Fault::StoreImm};
        RecordFault(trap_off, kKinds[src_kind], bytes, va.getIdx(), src_idx, disp, static_cast<u32>(src_imm));
    }

    Address Mem(const Reg64& va, int size_bits, s32 disp = 0) {
        ++trap_sites;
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

    void WriteTrackWithMap(const Reg64& va, s32 offset, const Reg64& page, const Reg64& map) {
        if (offset != 0) {
            c.lea(page, ptr[va + offset]);
        } else {
            c.mov(page, va);
        }
        c.shr(page, 12);
        c.cmp(byte[map + page], 0);
        Label cold, back;
        c.je(cold, CodeGenerator::T_NEAR);
        c.L(back);
        // A dirty-page miss needs two scratch registers, not a host call and a
        // full volatile register save. The page register is dead after the test.
        ++wt_cold_count;
        deferred.push_back([this, page, map, cold, back]() mutable {
            c.L(cold);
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
                c.jmp(back, CodeGenerator::T_NEAR);
                return;
            }
            const Reg64 tmp = page != rax && map != rax ? rax : page != rcx && map != rcx ? rcx : rdx;
            c.push(tmp);
            c.mov(byte[map + page], 1);
            for (int off : {344, 348}) {
                Label next;
                c.shr(page, 9);
                c.mov(tmp.cvt32(), dword[r15 + off]);
                c.test(tmp, tmp);
                c.jz(next);
                c.add(tmp, page);
                c.mov(byte[map + tmp], 1);
                c.L(next);
            }
            c.pop(tmp);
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
        WriteTrackWithMap(va, disp + first, page, map);
        if (last_byte != first) WriteTrackWithMap(va, disp + last_byte, page, map);
        if (status_reg >= 0) c.L(skip);
    }

    // ---- floating point NaN fixup ---------------------------------------------------------------------
    // Called with the result (and operands) still in their registers.
    // neg_op1: the operation negates operand 1 before the ARM NaN rules (FPMulSub = a - b * c)
    void NanFixScalar(u32 g, const Xmm& r, bool wide, int nops, bool neg_op1 = false) {
        const InstRec& i = I(g);
        if (wide) {
            c.vucomisd(r, r);
        } else {
            c.vucomiss(r, r);
        }
        Label cold, back;
        c.jp(cold, CodeGenerator::T_NEAR);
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
        deferred.push_back([this, s, ops, ridx, info, wide, neg_op1, cold, back]() mutable {
            c.L(cold);
            const int cs = ColdSub();
            c.sub(rsp, cs);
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
                    case 3: c.mov(rax, qword[rsp + cs + 16 * ops[k].reg]); break;
                    case 4: c.vpextrq(rax, X(ops[k].reg), 1); break;
                    default: continue;
                    }
                    c.mov(slot, rax);
                }
            }
            if (neg_op1) {
                c.btc(qword[rsp + kNanBuf + 16], wide ? 63 : 31);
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
            if (wide) {
                c.vmovq(X(ridx), qword[rsp + kNanBuf + 48]);
            } else {
                c.vmovd(X(ridx), dword[rsp + kNanBuf + 48]);
            }
            c.add(rsp, cs);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    // Cold call to the shared FP helper (aot_fp_helpers.h) in buffer mode. ops: XMM register
    // indices of the operands (-2: zero vector). res_kind: 0 xmm 128 bits, 1 xmm low 32, 2 xmm
    // low 64, 3 gpr 64. Call with the registers as they are at the jump to cold.
    void FpCold(Label cold, Label back, std::vector<int> ops, int ridx, int res_kind, u64 info) {
        const SaveSet s = LiveVolatile();
        ++fp_cold_count;
        deferred.push_back([this, s, ops, ridx, res_kind, info, cold, back]() mutable {
            c.L(cold);
            const int cs = ColdSub();
            c.sub(rsp, cs);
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
            c.add(rsp, cs);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    // Capture the actual operands, including scratch copies of spilled
    // values. Looking up the SSA location later can substitute the x86
    // NaN result for an input and incorrectly preserve its sign.
    void NanFixVectorRegs(const Xmm& r, bool wide, std::vector<int> ops) {
        const Xmm t = ScratchXmm();
        wide ? c.vcmpunordpd(t, r, r) : c.vcmpunordps(t, r, r);
        c.vptest(t, t);
        Label cold, back;
        c.jnz(cold, CodeGenerator::T_NEAR);
        c.L(back);
        const SaveSet s = LiveVolatile();
        const int ridx = r.getIdx();
        const u64 info = kNanVec | (wide ? 64 : 32) | (ops.size() == 3 ? kNanThree : 0);
        ++fp_cold_count;
        deferred.push_back([this, s, ops, ridx, info, cold, back]() mutable {
            c.L(cold);
            const int cs = ColdSub();
            c.sub(rsp, cs);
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
            c.add(rsp, cs);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
    }

    // ---- analysis ------------------------------------------------------------------------------------------
    void ChoosePins();
    bool HleMemcpyEligible();
    void EmitByteLoop(ByteLoop loop);
    void EmitHleMemcpy(Label& generic);
    void FlowFlags();
    void PrepareBlock(size_t bi);
    bool LowerInst(u32 g);
    void Terminal(size_t bi);
    void JumpTo(u64 pc, size_t bi);
    void AfterCall(const BlockRec& b, size_t bi);

    // Verified ABI facts (AbiScan) in use: exits keep only what someone can read there
    bool VerifiedAbi() const { return opts.verified_abi && !opts.aapcs_abi && fn.abi_known; }

    bool TermReadsFlags(const BlockRec& b) const {
        if (VerifiedAbi()) {
            const auto bk = static_cast<BlockKind>(b.kind);
            if (bk == BlockKind::Return) return fn.ret_keep.nzcv;
            if (bk == BlockKind::CallIndirect) return CallContinuationReadsFlags(b);
            if (bk == BlockKind::Call) {
                const auto it = fn.call_keep.find(b.end_pc);
                return it == fn.call_keep.end() || it->second.nzcv || CallContinuationReadsFlags(b);
            }
        }
        if (opts.aapcs_abi) {
            const auto bk = static_cast<BlockKind>(b.kind);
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
        return t < 0 || t >= static_cast<int>(flags_live_in.size()) || flags_live_in[t];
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
        bool reads_before_write = false;  // packed flags read before the block writes them
        bool writes = false;
    };
    Fusion ScanFusion(const BlockRec& b) const;
};

OwnCompiler::Fusion OwnCompiler::ScanFusion(const BlockRec& b) const {
    Fusion f;
    f.fused.assign(b.num_insts, 0);
    f.src.assign(b.num_insts, -1);
    s32 cur = -1;  // op instruction of the current flags, when re-emittable
    const auto consumer = [&](u32 k, u32 cond) {
        if (cond >= 14) {
            return;
        }
        if (cur >= 0 && FusedCC(SrcOf(fn.insts[cur]), cond) != kNone) {
            f.fused[k] = 1;
            f.src[k] = cur;
        } else if (!f.writes) {
            f.reads_before_write = true;
        }
    };
    for (u32 k = 0; k < b.num_insts; ++k) {
        const InstRec& i = fn.insts[b.first_inst + k];
        switch (static_cast<Op>(i.opcode)) {
        case Op::A64SetNZCV: {
            f.writes = true;
            cur = -1;
            if (i.args[0].kind == 1) {
                const InstRec& p = fn.insts[i.args[0].ref];
                if (p.opcode == O(Op::GetNZCVFromOp) && SrcOf(fn.insts[p.args[0].ref]) != Src::None) {
                    cur = static_cast<s32>(p.args[0].ref);
                }
            }
            break;
        }
        case Op::A64SetNZCVRaw:
            f.writes = true;
            cur = -1;
            break;
        case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV:
            consumer(k, static_cast<u32>(i.args[0].imm));
            break;
        case Op::A64GetNZCVRaw: case Op::A64GetCFlag:
            if (!f.writes) {
                f.reads_before_write = true;
            }
            break;
        default:
            break;
        }
    }
    if (b.kind == static_cast<u32>(BlockKind::Cond) && b.cond < 14) {
        if (cur >= 0 && FusedCC(SrcOf(fn.insts[cur]), b.cond) != kNone) {
            f.term_fused = true;
            f.term_src = cur;
        } else if (!f.writes) {
            f.reads_before_write = true;
        }
    }
    return f;
}

void OwnCompiler::ChoosePins() {
    std::fill(std::begin(gpr_pin), std::end(gpr_pin), -1);
    std::fill(std::begin(gpr_xmm_pin), std::end(gpr_xmm_pin), -1);
    std::fill(std::begin(gpr_xmm_lane), std::end(gpr_xmm_lane), 0);
    std::fill(std::begin(gpr_xmm_partner), std::end(gpr_xmm_partner), -1);
    std::fill(std::begin(q_pin), std::end(q_pin), -1);
    local_gpr_pins.clear();
    xmm_gpr_pins.clear();
    wt_map_reg = -1;
    wt_map_borrowed_global = -1;
    gpr_local_pin_mask = 0;
    xmm_local_pin_mask = 0;
    per_exit_flush = false;
    needs_entry_prologue = false;

    for (const auto& [g, h] : kGlobalGprPins) {
        gpr_pin[g] = h;
    }
    for (const auto& [q, h] : kGlobalXmmPins) {
        q_pin[q] = h;
    }
    // Reserve r11 across the entire tier, including dispatch and side exits.
    if (PinX8()) gpr_pin[8] = 11;
    if (host_entry || fn.blocks.empty()) {
        return;
    }

    const size_t nb = fn.blocks.size();
    // 1. CFG predecessors, reachability, and loop detection (blocks on a cycle with a back-edge t <= u)
    std::vector<std::vector<size_t>> preds(nb);
    std::vector<std::vector<size_t>> succs(nb);
    for (size_t bi = 0; bi < nb; ++bi) {
        const auto kind = static_cast<BlockKind>(fn.blocks[bi].kind);
        const int ns = (kind == BlockKind::Jump || kind == BlockKind::Call || kind == BlockKind::CallIndirect) ? 1
                       : (kind == BlockKind::Cond || kind == BlockKind::CheckBit) ? 2 : 0;
        for (int s = 0; s < ns; ++s) {
            const int t = block_of_pc_index[bi * 2 + s];
            if (t >= 0) {
                succs[bi].push_back(static_cast<size_t>(t));
                preds[static_cast<size_t>(t)].push_back(bi);
            }
        }
        if (kind == BlockKind::IndirectJump) {
            if (auto it = fn.indirect_targets.find(fn.blocks[bi].end_pc); it != fn.indirect_targets.end()) {
                for (u64 tgt : it->second) {
                    const int t = BlockIndex(tgt);
                    if (t >= 0) {
                        succs[bi].push_back(static_cast<size_t>(t));
                        preds[static_cast<size_t>(t)].push_back(bi);
                    }
                }
            }
        }
    }
    std::vector<bool> reachable(nb, false);
    {
        std::vector<size_t> q{0};
        reachable[0] = true;
        for (size_t qi = 0; qi < q.size(); ++qi) {
            for (size_t s : succs[q[qi]]) {
                if (!reachable[s]) {
                    reachable[s] = true;
                    q.push_back(s);
                }
            }
        }
    }
    std::vector<bool> in_loop;
    const bool any_loop = NxCpu::Aot::Cfg::MarkLoops(succs, preds, is_loop_header, in_loop);

    // 2. Scan instructions: FP/SIMD presence, per-block use/def masks, and weighted register scores
    bool fn_has_xmm = false;
    std::vector<u32> blk_use(nb, 0), blk_def(nb, 0);
    std::vector<bool> blk_has_early_exit(nb, false);
    int global_used[32] = {};
    int global_loop_used[32] = {};
    int gpr_score[32] = {};
    int gpr_loop_score[32] = {};
    int copy64_score[32] = {};
    int other_score[32] = {};
    bool gpr_written[32] = {};
    int call_weight_sum = 0;
    int loop_wt_stores = 0;
    int total_wt_stores = 0;

    for (size_t bi = 0; bi < nb; ++bi) {
        const BlockRec& b = fn.blocks[bi];
        const int wt = in_loop[bi] ? 16 : 1;
        const auto bkind = static_cast<BlockKind>(b.kind);
        if (bkind == BlockKind::Call || bkind == BlockKind::CallIndirect) {
            call_weight_sum += wt;
        }
        const u32 bfirst = b.first_inst;
        const u32 bn = b.num_insts;
        // Count how each instruction's result is used inside this block (for copy64_score)
        std::vector<u8> used_only_by_wmem64(bn, 1);
        std::vector<u8> has_any_user(bn, 0);
        for (u32 k = 0; k < bn; ++k) {
            const InstRec& i = fn.insts[bfirst + k];
            const u16 o = i.opcode;
            if (o == O(Op::Identity) || o == O(Op::Void)) continue;
            for (int a = 0; a < i.nargs; ++a) {
                if (i.args[a].kind == 1 && i.args[a].ref >= bfirst && i.args[a].ref < bfirst + bn) {
                    const u32 idx = i.args[a].ref - bfirst;
                    has_any_user[idx] = 1;
                    const bool is_w64_data = (o == O(Op::A64WriteMemory64) && a == 2);
                    if (!is_w64_data) {
                        used_only_by_wmem64[idx] = 0;
                    }
                }
            }
        }
        if (b.term_value != ~0u) {
            const InstRec& tv = fn.insts[b.term_value];
            if (tv.args[0].kind == 1 && tv.args[0].ref >= bfirst && tv.args[0].ref < bfirst + bn) {
                used_only_by_wmem64[tv.args[0].ref - bfirst] = 0;
            }
        }

        u32 def_so_far = 0;
        for (u32 k = 0; k < bn; ++k) {
            const InstRec& i = fn.insts[bfirst + k];
            const u16 o = i.opcode;
            if (!fn_has_xmm) {
                if (GuestQOf(i) >= 0 || (i.type & kU128) || IsFpScalar(o) ||
                    o == O(Op::FPCompare32) || o == O(Op::FPCompare64) ||
                    o == O(Op::FPNeg32) || o == O(Op::FPNeg64) || o == O(Op::FPAbs32) || o == O(Op::FPAbs64) ||
                    o == O(Op::FPSqrt32) || o == O(Op::FPSqrt64) ||
                    o == O(Op::FPMin32) || o == O(Op::FPMin64) || o == O(Op::FPMax32) || o == O(Op::FPMax64) ||
                    o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) ||
                    o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64) ||
                    o == O(Op::FPDoubleToSingle) || o == O(Op::FPSingleToDouble) ||
                    o == O(Op::FPFixedU32ToSingle) || o == O(Op::FPFixedS32ToSingle) ||
                    o == O(Op::FPFixedU32ToDouble) || o == O(Op::FPFixedS32ToDouble) ||
                    o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedS64ToSingle) ||
                    o == O(Op::FPFixedU64ToDouble) || o == O(Op::FPFixedS64ToDouble) ||
                    o == O(Op::FPSingleToFixedS32) || o == O(Op::FPSingleToFixedS64) ||
                    o == O(Op::FPSingleToFixedU32) || o == O(Op::FPSingleToFixedU64) ||
                    o == O(Op::FPDoubleToFixedS32) || o == O(Op::FPDoubleToFixedS64) ||
                    o == O(Op::FPDoubleToFixedU32) || o == O(Op::FPDoubleToFixedU64) ||
                    o == O(Op::A64ReadMemory128) || o == O(Op::A64WriteMemory128) ||
                    o == O(Op::ZeroVector) || o == O(Op::ZeroExtendLongToQuad) ||
                    o == O(Op::VectorGetElement32) || o == O(Op::VectorGetElement64) ||
                    o == O(Op::VectorSetElement32) || o == O(Op::VectorSetElement64) ||
                    o == O(Op::VectorBroadcast32) || o == O(Op::VectorBroadcast64) ||
                    o == O(Op::VectorBroadcastLower8) || o == O(Op::VectorBroadcastLower16) || o == O(Op::VectorBroadcastLower32) ||
                    o == O(Op::VectorBroadcastElement32) || o == O(Op::VectorBroadcastElement64) ||
                    o == O(Op::VectorBroadcastElementLower8) || o == O(Op::VectorBroadcastElementLower16) || o == O(Op::VectorBroadcastElementLower32) ||
                    o == O(Op::VectorInterleaveLower8) || o == O(Op::VectorInterleaveLower16) ||
                    o == O(Op::VectorInterleaveLower32) || o == O(Op::VectorInterleaveLower64) ||
                    o == O(Op::VectorInterleaveUpper8) || o == O(Op::VectorInterleaveUpper16) ||
                    o == O(Op::VectorInterleaveUpper32) || o == O(Op::VectorInterleaveUpper64) ||
                    o == O(Op::VectorExtract) || o == O(Op::VectorExtractLower) ||
                    o == O(Op::VectorEqual8) || o == O(Op::VectorEqual16) || o == O(Op::VectorEqual32) || o == O(Op::VectorEqual64) ||
                    o == O(Op::VectorZeroUpper) || o == O(Op::VectorAnd) || o == O(Op::VectorOr) ||
                    o == O(Op::VectorEor) || o == O(Op::VectorAndNot) ||
                    o == O(Op::FPVectorAbs32) || o == O(Op::FPVectorAbs64) ||
                    o == O(Op::FPVectorNeg32) || o == O(Op::FPVectorNeg64) ||
                    o == O(Op::FPVectorMin32) || o == O(Op::FPVectorMin64) ||
                    o == O(Op::FPVectorMax32) || o == O(Op::FPVectorMax64) ||
                    o == O(Op::FPVectorMinNumeric32) || o == O(Op::FPVectorMinNumeric64) ||
                    o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64) ||
                    o == O(Op::FPVectorAdd32) || o == O(Op::FPVectorAdd64) ||
                    o == O(Op::FPVectorSub32) || o == O(Op::FPVectorSub64) ||
                    o == O(Op::FPVectorMul32) || o == O(Op::FPVectorMul64) ||
                    o == O(Op::FPVectorMulAdd32) || o == O(Op::FPVectorMulAdd64)) {
                    fn_has_xmm = true;
                }
            }
            if (o == O(Op::A64CallSupervisor) || o == O(Op::A64ExceptionRaised)) {
                blk_has_early_exit[bi] = true;
            }
            if (!(i.flags & InstWriteTrackSkip) &&
                (o == O(Op::A64WriteMemory8) || o == O(Op::A64WriteMemory16) || o == O(Op::A64WriteMemory32) ||
                 o == O(Op::A64WriteMemory64) || o == O(Op::A64WriteMemory128))) {
                ++total_wt_stores;
                if (in_loop[bi]) ++loop_wt_stores;
            }
            const int gg = GuestGprOf(i);
            if (gg < 0) continue;
            if (gpr_pin[gg] >= 0) {
                // Preserve the memcpy recognizer's live-input guard when
                // X8 moves out of the memory-backed register set.
                if (gg == 8) {
                    if (IsGuestWrite(i)) {
                        def_so_far |= 1u << gg;
                        blk_def[bi] |= 1u << gg;
                    } else if (!(def_so_far & (1u << gg))) {
                        blk_use[bi] |= 1u << gg;
                    }
                }
                global_used[gg] += wt;
                if (in_loop[bi]) {
                    global_loop_used[gg] += wt;
                }
                continue;
            }
            if (gg >= 31) continue;
            const bool is_wr = IsGuestWrite(i);
            if (is_wr) {
                gpr_written[gg] = true;
                def_so_far |= 1u << gg;
                blk_def[bi] |= 1u << gg;
            } else {
                if (!((def_so_far >> gg) & 1u)) {
                    blk_use[bi] |= 1u << gg;
                }
            }
            gpr_score[gg] += wt;
            if (in_loop[bi]) {
                gpr_loop_score[gg] += wt;
            }
            bool is_copy64 = false;
            if (o == O(Op::A64GetX) && has_any_user[k] && used_only_by_wmem64[k]) {
                is_copy64 = true;
            } else if (o == O(Op::A64SetX) && i.args[1].kind == 1 && i.args[1].ref >= bfirst &&
                       i.args[1].ref < bfirst + bn &&
                       fn.insts[i.args[1].ref].opcode == O(Op::A64ReadMemory64)) {
                is_copy64 = true;
            }
            if (is_copy64) {
                copy64_score[gg] += wt;
            } else {
                other_score[gg] += wt;
            }
        }
    }

    const bool prune = CallLiveness() && has_calls;
    const auto is_call = [&](size_t bi) {
        const auto kind = static_cast<BlockKind>(fn.blocks[bi].kind);
        return kind == BlockKind::Call || kind == BlockKind::CallIndirect;
    };
    // 3. Function-wide live_in, may_def_out, and must_def_out dataflow for guest GPRs 0..30
    std::vector<u32> live_in(nb, 0);
    for (bool changed = !prune; changed;) {
        changed = false;
        for (size_t bi = nb; bi-- > 0;) {
            u32 out = 0;
            for (size_t s : succs[bi]) {
                out |= live_in[s];
            }
            const u32 in = blk_use[bi] | (out & ~blk_def[bi]);
            if (in != live_in[bi]) {
                live_in[bi] = in;
                changed = true;
            }
        }
    }
    gpr_live_in = live_in;
    may_def_in.assign(nb, 0);
    may_def_out.assign(nb, 0);
    must_def_out.assign(nb, ~0u);
    must_def_out[0] = blk_def[0];
    may_def_out[0] = blk_def[0];
    for (size_t bi = 1; bi < nb; ++bi) {
        if (!reachable[bi]) must_def_out[bi] = 0;
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            u32 may_in = 0;
            u32 must_in = (bi == 0) ? 0u : ~0u;
            for (size_t p : preds[bi]) {
                if (!reachable[p]) continue;
                // Both direct and indirect calls publish all dirty local pins.
                // A normal return starts with a fresh guest state.
                if (prune && is_call(p)) {
                    must_in = 0;
                    continue;
                }
                may_in |= may_def_out[p];
                must_in &= must_def_out[p];
            }
            may_def_in[bi] = may_in;
            const u32 new_may = may_in | blk_def[bi];
            const u32 new_must = must_in | blk_def[bi];
            if (new_may != may_def_out[bi] || new_must != must_def_out[bi]) {
                may_def_out[bi] = new_may;
                must_def_out[bi] = new_must;
                changed = true;
            }
        }
    }

    if (prune) {
        // Work backwards from every observable flush. At merges a pin can be
        // dirty on one path only. The other path must supply its old value
        // even if the guest never reads it before the flush. Calls break
        // liveness because the successor reloads from the callee's state.
        std::fill(gpr_live_in.begin(), gpr_live_in.end(), 0);
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t bi = nb; bi-- > 0;) {
                u32 out = 0;
                if (is_call(bi) || succs[bi].empty() || blk_has_early_exit[bi]) {
                    out = may_def_out[bi];
                }
                if (!is_call(bi)) {
                    for (size_t next : succs[bi]) out |= gpr_live_in[next];
                }
                u32 in = blk_use[bi] | (out & ~blk_def[bi]);
                if (is_loop_header[bi] || bi == 0 || blk_has_early_exit[bi]) in |= may_def_in[bi];
                if (in != gpr_live_in[bi]) {
                    gpr_live_in[bi] = in;
                    changed = true;
                }
            }
        }
    }

    // A poll is an exit before the header executes. A pin written on
    // only some incoming paths needs the original value on the others.
    u32 partial_at_poll = 0;
    if (opts.preempt_check) {
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!is_loop_header[bi]) continue;
            u32 all = bi == 0 ? 0u : ~0u;
            for (size_t p : preds[bi]) all &= must_def_out[p];
            partial_at_poll |= may_def_in[bi] & ~all;
        }
    }
    const auto can_skip_entry_load = [&](int g) -> bool {
        if (prune) return !(gpr_live_in[0] & (1u << g));
        if ((partial_at_poll >> g) & 1u) return false;
        if (has_calls || ((live_in[0] >> g) & 1u)) {
            return false;
        }
        bool any_may = false, all_must = true;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            const auto kind = static_cast<BlockKind>(fn.blocks[bi].kind);
            const bool is_exit = kind == BlockKind::Return || kind == BlockKind::TailCall ||
                                 kind == BlockKind::IndirectJump || kind == BlockKind::Exit ||
                                 blk_has_early_exit[bi];
            if (!is_exit) continue;
            const bool must = ((must_def_out[bi] >> g) & 1u) != 0;
            const bool may = ((may_def_out[bi] >> g) & 1u) != 0;
            if (may && !must) {
                return false;  // written on some paths to this exit, not all -> must load at entry
            }
            any_may |= may;
            all_must &= must;
        }
        // The exits share one epilogue that stores every written pin: an exit reached without the
        // write would store an unloaded register.
        return !any_may || all_must;
    };

    if (fn.byte_loop != ByteLoop::None) return; // the vector probe needs the global pin layout
    // 4. Assign XMM-backed GPR pins (preferring 128-bit LDP/STP pairs) in integer-only functions
    if (!fn_has_xmm) {
        // Score contiguous (base+off, base+off+8) LDP/STP guest register pairs across the function
        int pair_score[32][32] = {};
        const auto split_raw = [&](u32 bfirst, u32 bn, const ArgRec& arg) -> std::pair<u32, s64> {
            if (arg.kind != 1 || arg.ref < bfirst || arg.ref >= bfirst + bn) return {~0u, 0};
            const InstRec& ai = fn.insts[arg.ref];
            const u16 ao = ai.opcode;
            if ((ao == O(Op::Add64) || ao == O(Op::Sub64)) && ai.args[0].kind == 1 && ai.args[1].kind == 2 &&
                ai.args[2].kind == 2) {
                const bool neutral = (ao == O(Op::Add64)) ? (ai.args[2].imm == 0) : (ai.args[2].imm == 1);
                if (neutral && !(ao == O(Op::Sub64) && static_cast<s64>(ai.args[1].imm) == INT64_MIN)) {
                    const s64 imm = static_cast<s64>(ai.args[1].imm);
                    return {ai.args[0].ref, ao == O(Op::Add64) ? imm : -imm};
                }
            }
            return {arg.ref, 0};
        };
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            const BlockRec& b = fn.blocks[bi];
            const int wt = in_loop[bi] ? 8 : 1;
            const u32 bf = b.first_inst, bn = b.num_insts;
            // Map each ReadMemory64 to its target A64SetX guest GPR (if any)
            std::vector<s8> read_to_g(bn, -1);
            for (u32 k = 0; k < bn; ++k) {
                const InstRec& i = fn.insts[bf + k];
                if (i.opcode == O(Op::A64SetX) && i.args[1].kind == 1 && i.args[1].ref >= bf && i.args[1].ref < bf + bn &&
                    fn.insts[i.args[1].ref].opcode == O(Op::A64ReadMemory64)) {
                    const int gg = GuestGprOf(i);
                    if (gg >= 0 && gg < 31 && gpr_pin[gg] < 0) {
                        read_to_g[i.args[1].ref - bf] = static_cast<s8>(gg);
                    }
                }
            }
            for (u32 k1 = 0; k1 < bn; ++k1) {
                const InstRec& i1 = fn.insts[bf + k1];
                if (i1.opcode == O(Op::A64ReadMemory64) && read_to_g[k1] >= 0) {
                    const auto [b1, d1] = split_raw(bf, bn, i1.args[1]);
                    if (b1 == ~0u) continue;
                    for (u32 k2 = k1 + 1; k2 < bn; ++k2) {
                        const InstRec& i2 = fn.insts[bf + k2];
                        if (i2.opcode == O(Op::A64WriteMemory8) || i2.opcode == O(Op::A64WriteMemory16) ||
                            i2.opcode == O(Op::A64WriteMemory32) || i2.opcode == O(Op::A64WriteMemory64) ||
                            i2.opcode == O(Op::A64WriteMemory128)) break;
                        if (i2.opcode == O(Op::A64ReadMemory64) && read_to_g[k2] >= 0 && read_to_g[k2] != read_to_g[k1]) {
                            const auto [b2, d2] = split_raw(bf, bn, i2.args[1]);
                            if (b2 == b1 && d2 == d1 + 8) {
                                pair_score[read_to_g[k1]][read_to_g[k2]] += wt;
                                break;
                            }
                        }
                    }
                } else if (i1.opcode == O(Op::A64WriteMemory64) && i1.args[2].kind == 1 && i1.args[2].ref >= bf &&
                           i1.args[2].ref < bf + bn && fn.insts[i1.args[2].ref].opcode == O(Op::A64GetX)) {
                    const int g1 = GuestGprOf(fn.insts[i1.args[2].ref]);
                    if (g1 < 0 || g1 >= 31 || gpr_pin[g1] >= 0) continue;
                    const auto [b1, d1] = split_raw(bf, bn, i1.args[1]);
                    if (b1 == ~0u) continue;
                    for (u32 k2 = k1 + 1; k2 < bn; ++k2) {
                        const InstRec& i2 = fn.insts[bf + k2];
                        if (i2.opcode == O(Op::A64ReadMemory64) || i2.opcode == O(Op::A64ReadMemory32) ||
                            i2.opcode == O(Op::A64ReadMemory16) || i2.opcode == O(Op::A64ReadMemory8)) break;
                        if (i2.opcode == O(Op::A64WriteMemory64)) {
                            if (i2.args[2].kind == 1 && i2.args[2].ref >= bf && i2.args[2].ref < bf + bn &&
                                fn.insts[i2.args[2].ref].opcode == O(Op::A64GetX)) {
                                const int g2 = GuestGprOf(fn.insts[i2.args[2].ref]);
                                const auto [b2, d2] = split_raw(bf, bn, i2.args[1]);
                                if (g2 >= 0 && g2 < 31 && gpr_pin[g2] < 0 && g2 != g1 && b2 == b1 && d2 == d1 + 8) {
                                    pair_score[g1][g2] += wt;
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }

        const auto eligible_copy64 = [&](int g) {
            return gpr_pin[g] < 0 && gpr_xmm_pin[g] < 0 && copy64_score[g] >= 4 && copy64_score[g] >= 2 * other_score[g];
        };
        struct PairCand { int g1, g2, score; };
        std::vector<PairCand> pcands;
        for (int g1 = 0; g1 < 31; ++g1) {
            if (!eligible_copy64(g1)) continue;
            for (int g2 = 0; g2 < 31; ++g2) {
                if (g2 == g1 || !eligible_copy64(g2)) continue;
                if (pair_score[g1][g2] >= 4) {
                    pcands.push_back(PairCand{g1, g2, pair_score[g1][g2]});
                }
            }
        }
        std::sort(pcands.begin(), pcands.end(), [&](const PairCand& a, const PairCand& b) {
            if (a.score != b.score) return a.score > b.score;
            const bool adj_a = (a.g2 == a.g1 + 1), adj_b = (b.g2 == b.g1 + 1);
            if (adj_a != adj_b) return adj_a > adj_b;
            return a.g1 != b.g1 ? a.g1 < b.g1 : a.g2 < b.g2;
        });

        static constexpr int kXmmGprPool[5] = {6, 5, 4, 3, 2};  // xmm7..15 hold global Q0..Q8 pins
        size_t pool_idx = 0;
        for (const auto& pc : pcands) {
            if (pool_idx >= 5) break;
            if (gpr_xmm_pin[pc.g1] >= 0 || gpr_xmm_pin[pc.g2] >= 0) continue;
            const int hx = kXmmGprPool[pool_idx++];
            gpr_xmm_pin[pc.g1] = hx;
            gpr_xmm_lane[pc.g1] = 0;
            gpr_xmm_partner[pc.g1] = static_cast<s8>(pc.g2);
            gpr_xmm_pin[pc.g2] = hx;
            gpr_xmm_lane[pc.g2] = 1;
            gpr_xmm_partner[pc.g2] = static_cast<s8>(pc.g1);
            xmm_local_pin_mask |= 1u << hx;
            xmm_gpr_pins.push_back(XmmGprPin{pc.g1, pc.g2, hx, gpr_written[pc.g1], gpr_written[pc.g2],
                                             can_skip_entry_load(pc.g1), can_skip_entry_load(pc.g2)});
        }

        // Remaining solo copy64 candidates
        std::vector<int> cands;
        for (int g = 0; g < 31; ++g) {
            if (eligible_copy64(g)) {
                cands.push_back(g);
            }
        }
        std::sort(cands.begin(), cands.end(), [&](int a, int b) {
            return copy64_score[a] != copy64_score[b] ? copy64_score[a] > copy64_score[b] : a < b;
        });
        for (int g : cands) {
            if (pool_idx >= 5) break;
            const int hx = kXmmGprPool[pool_idx++];
            gpr_xmm_pin[g] = hx;
            gpr_xmm_lane[g] = 0;
            gpr_xmm_partner[g] = -1;
            xmm_local_pin_mask |= 1u << hx;
            xmm_gpr_pins.push_back(XmmGprPin{g, -1, hx, gpr_written[g], false, can_skip_entry_load(g), true});
        }
    }

    // 5. Assign function-local GPR pins (r11, r10, plus low-use global pins for hot loops)
    bool has_abnormal_exit = false;
    for (size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi]) continue;
        const auto bk = static_cast<BlockKind>(fn.blocks[bi].kind);
        if (bk == BlockKind::IndirectJump || bk == BlockKind::Exit || bk == BlockKind::TailCall || blk_has_early_exit[bi]) {
            has_abnormal_exit = true;
            break;
        }
    }
    const auto is_aapcs_caller_scratch = [&](int g) {
        const bool scratch = (g >= 4 && g <= 7) || (g >= 9 && g <= 17);
        if (VerifiedAbi()) {  // dead at every exit: returns only, and no caller reads it
            return scratch && !has_abnormal_exit && !has_calls && !((fn.ret_keep.x >> g) & 1u);
        }
        return opts.aapcs_abi && !has_abnormal_exit && scratch;
    };

    std::vector<int> gpr_cands;
    const int min_score = has_calls
                              ? (opts.aggressive_alloc ? std::max(6, call_weight_sum / 2) : std::max(4, 2 * (1 + call_weight_sum)))
                              : (any_loop ? 3 : 4);
    for (int g = 0; g < 31; ++g) {
        if (gpr_pin[g] < 0 && gpr_xmm_pin[g] < 0 && gpr_score[g] >= min_score) {
            gpr_cands.push_back(g);
        }
    }
    std::sort(gpr_cands.begin(), gpr_cands.end(), [&](int a, int b) {
        const int sa = gpr_score[a] + (has_calls && opts.aapcs_abi && a >= 19 ? 4 : 0);
        const int sb = gpr_score[b] + (has_calls && opts.aapcs_abi && b >= 19 ? 4 : 0);
        return sa != sb ? sa > sb : a < b;
    });

    // Pool: free volatile regs r11, r10 first; then global pins sorted by lowest usage (for hot loops)
    std::vector<std::pair<int, int>> host_pool;  // (host_reg, borrowed_global or -1)
    if (!PinX8()) host_pool.push_back({11, -1});
    host_pool.push_back({10, -1});
    if (any_loop) {
        std::vector<std::pair<int, int>> glob_cands;
        for (const auto& [gg, hh] : kGlobalGprPins) {
            if (gg != 30) {
                glob_cands.push_back({hh, gg});
            }
        }
        std::sort(glob_cands.begin(), glob_cands.end(), [&](const auto& a, const auto& b) {
            return global_used[a.second] != global_used[b.second] ? global_used[a.second] < global_used[b.second]
                                                                  : a.second < b.second;
        });
        for (const auto& gc : glob_cands) {
            host_pool.push_back(gc);
        }
    }
    size_t pi = 0;
    for (int g : gpr_cands) {
        if (pi >= host_pool.size()) break;
        const auto [host, bglob] = host_pool[pi];
        if (bglob >= 0) {
            // Only borrow a global pin if candidate is genuinely hot in a loop and beats global pin usage
            const int min_loop = opts.aggressive_alloc ? 8 : 16;
            const int borrow_margin = (opts.aggressive_alloc ? 4 : 16) + 4 * call_weight_sum;
            if (gpr_loop_score[g] < min_loop || gpr_score[g] <= global_used[bglob] + borrow_margin) {
                continue;
            }
        }
        ++pi;
        const bool aapcs_dead = is_aapcs_caller_scratch(g);
        const bool skip_load = aapcs_dead ? !((live_in[0] >> g) & 1u) : can_skip_entry_load(g);
        const bool needs_flush = aapcs_dead ? false : gpr_written[g];
        if (bglob >= 0) {
            gpr_pin[bglob] = -1;
            gpr_pin[g] = host;
            local_gpr_pins.push_back(LocalGprPin{g, host, bglob, needs_flush, skip_load});
        } else {
            gpr_pin[g] = host;
            gpr_local_pin_mask |= 1u << host;
            local_gpr_pins.push_back(LocalGprPin{g, host, -1, needs_flush, skip_load});
        }
    }

    if (HasLocalPins()) {
        bool all_skip = !has_calls;
        for (const auto& p : local_gpr_pins) {
            if (p.borrowed_global >= 0 || !p.skip_entry_load) all_skip = false;
        }
        for (const auto& p : xmm_gpr_pins) {
            if (!p.skip_entry_lo || (p.g_hi >= 0 && !p.skip_entry_hi)) all_skip = false;
        }
        per_exit_flush = all_skip;
        needs_entry_prologue = !all_skip;
    }

    // 6. Hoist kStWtMap into a free volatile register (zero borrow!) or loop-unused global pin
    if (!opts.hw_write_track && fn.byte_loop == ByteLoop::None &&
        (loop_wt_stores >= 2 || (!has_calls && total_wt_stores >= 4)) &&
        (!has_calls || call_weight_sum < loop_wt_stores)) {
        if (pi < host_pool.size() && host_pool[pi].second < 0) {
            const int host = host_pool[pi++].first;
            wt_map_reg = host;
            wt_map_borrowed_global = -1;
            gpr_local_pin_mask |= 1u << host;
            needs_entry_prologue = true;
            per_exit_flush = false;
        } else if (any_loop && loop_wt_stores >= 2) {
            int pick_g = -1, pick_h = -1, pick_used = INT32_MAX;
            for (const auto& [gg, hh] : kGlobalGprPins) {
                if (gg != 30 && gpr_pin[gg] >= 0 && global_loop_used[gg] == 0 &&
                    global_used[gg] + 4 < loop_wt_stores * 8) {
                    if (global_used[gg] < pick_used || (global_used[gg] == pick_used && gg == 19)) {
                        pick_g = gg;
                        pick_h = hh;
                        pick_used = global_used[gg];
                    }
                }
            }
            if (pick_g >= 0) {
                gpr_pin[pick_g] = -1;
                wt_map_reg = pick_h;
                wt_map_borrowed_global = pick_g;
                needs_entry_prologue = true;
                per_exit_flush = false;
            }
        }
    }

    // A common epilogue would write pins deliberately left unloaded.
    if (prune && HasLocalPins()) per_exit_flush = true;
    use_self_entry = false;
    if (!host_entry && HasLocalPins() && needs_entry_prologue && wt_map_reg < 0) {
        bool any_borrow = false;
        for (const auto& p : local_gpr_pins) {
            if (p.borrowed_global >= 0) any_borrow = true;
        }
        use_self_entry = !any_borrow && !opts.preempt_check;
    }
}

void OwnCompiler::FlowFlags() {
    const size_t nb = fn.blocks.size();
    std::vector<Fusion> fus(nb);
    std::vector<bool> barrier(nb);
    for (size_t k = 0; k < nb; ++k) {
        const auto& b = fn.blocks[k];
        fus[k] = ScanFusion(b);
        for (u32 j = 0; j < b.num_insts; ++j) {
            const u16 o = fn.insts[b.first_inst + j].opcode;
            if (o == O(Op::A64CallSupervisor) || o == O(Op::A64ExceptionRaised)) barrier[k] = true;
        }
    }
    flags_live_in.assign(nb, false);
    poll_only.assign(nb, false);
    if (opts.preempt_check) after_poll.resize(nb);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = nb; k-- > 0;) {
            const BlockRec& b = fn.blocks[k];
            bool out = TermReadsFlags(b);
            if (b.kind == static_cast<u32>(BlockKind::Cond) && !fus[k].term_fused && b.cond < 14) {
                out = true;
            }
            const int n = b.kind == static_cast<u32>(BlockKind::Jump) ? 1
                          : (b.kind == static_cast<u32>(BlockKind::Cond) || b.kind == static_cast<u32>(BlockKind::CheckBit)) ? 2
                                                                                                                                : 0;
            for (int s = 0; s < n; ++s) {
                const int t = block_of_pc_index[k * 2 + s];
                if (t >= 0 && flags_live_in[t]) {
                    out = true;
                }
            }
            const bool poll = opts.preempt_check && k < is_loop_header.size() && is_loop_header[k];
            const bool needs = fus[k].reads_before_write || (!fus[k].writes && (out || barrier[k]));
            poll_only[k] = poll && !needs;
            const bool in = poll || needs;
            if (in && !flags_live_in[k]) {
                flags_live_in[k] = true;
                changed = true;
            }
        }
    }
}

void OwnCompiler::PrepareBlock(size_t bi) {
    const BlockRec& b = fn.blocks[bi];
    cur_bi = bi;
    blk = &b;
    base = b.first_inst;
    const u32 n = b.num_insts;
    loc.assign(n, Loc{});
    last.assign(n, -1);
    xmm_class.assign(n, false);
    needed.assign(n, false);
    live_after.assign(n, false);
    alias_ok.assign(n, false);
    pseudo_of.assign(n, {});
    std::fill(std::begin(gpr_owner), std::end(gpr_owner), kFree);
    std::fill(std::begin(xmm_owner), std::end(xmm_owner), kFree);
    for (int g = 0; g < 32; ++g) {
        if (gpr_pin[g] >= 0) {
            gpr_owner[gpr_pin[g]] = kPinned;
        }
        if (gpr_xmm_pin[g] >= 0) {
            xmm_owner[gpr_xmm_pin[g]] = kPinned;
        }
        if (q_pin[g] >= 0) {
            xmm_owner[q_pin[g]] = kPinned;
        }
    }
    if (wt_map_reg >= 0) {
        gpr_owner[wt_map_reg] = kPinned;
    }
    gpr_owner[4] = kPinned;   // rsp
    gpr_owner[14] = kPinned;  // membase
    gpr_owner[15] = kPinned;  // state
    page_base_val = 0;
    page_base_first = page_base_last = -1;
    page_base_reg = -1;
    free_slots.clear();
    slots_used = 0;

    const Fusion f = ScanFusion(b);
    fused = f.fused;
    fuse_src = f.src;
    const auto use = [&](u32 v, int pos) {
        if (v >= base && v < base + n) {
            last[v - base] = std::max(last[v - base], pos);
        }
    };
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        if (i.opcode == O(Op::Identity) || i.opcode == O(Op::Void)) {
            continue;
        }
        if (IsPseudo(i.opcode)) {
            if (i.args[0].kind != 1 || i.args[0].ref < base || i.args[0].ref >= base + n) {
                Fail("flags of a folded operation");
                return;
            }
            pseudo_of[i.args[0].ref - base].push_back(base + k);
            continue;
        }
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1) {
                use(i.args[a].ref, static_cast<int>(k));
            }
        }
        if (i.opcode == O(Op::VectorTableLookup128) && i.args[1].kind == 1) {
            // VectorTable is a list of operands, materialized only at the lookup.
            for (const auto& a : I(i.args[1].ref).args) {
                if (a.kind == 1) use(a.ref, static_cast<int>(k));
            }
        }
        if (f.fused[k]) {
            const InstRec& op = fn.insts[f.src[k]];
            if (SrcOf(op) == Src::Logic) {
                use(static_cast<u32>(f.src[k]), static_cast<int>(k));
            } else {
                for (int a = 0; a < 2; ++a) {
                    if (op.args[a].kind == 1) {
                        use(op.args[a].ref, static_cast<int>(k));
                    }
                }
            }
        }
    }
    if (b.term_value != ~0u) {
        const InstRec& t = fn.insts[b.term_value];
        if (t.args[0].kind == 1) {
            use(t.args[0].ref, static_cast<int>(n));
        }
    }
    if (f.term_fused) {
        const InstRec& op = fn.insts[f.term_src];
        if (SrcOf(op) == Src::Logic) {
            use(static_cast<u32>(f.term_src), static_cast<int>(n));
        } else {
            for (int a = 0; a < 2; ++a) {
                if (op.args[a].kind == 1) {
                    use(op.args[a].ref, static_cast<int>(n));
                }
            }
        }
        fuse_term_src = f.term_src;
    } else {
        fuse_term_src = -1;
    }
    for (u32 k = 0; k < n; ++k) {
        if (last[k] < 0) {
            last[k] = static_cast<int>(k);
        }
    }

    // flags: SetNZCV live after? Also detect Cond-terminal NZCV sinking when exactly one successor needs flags.
    sink_term_nzcv = false;
    sink_live0 = false;
    sink_live1 = false;
    {
        bool live_internal = TermReadsFlags(b) || (b.kind == static_cast<u32>(BlockKind::Cond) && !f.term_fused && b.cond < 14);
        bool live = live_internal;
        const bool can_sink_cond = b.kind == static_cast<u32>(BlockKind::Cond) && f.term_fused && b.cond < 14;
        const int t0 = can_sink_cond ? block_of_pc_index[bi * 2 + 0] : -1;
        const int t1 = can_sink_cond ? block_of_pc_index[bi * 2 + 1] : -1;
        const bool l0 = t0 >= 0 && flags_live_in[t0];
        const bool l1 = t1 >= 0 && flags_live_in[t1];
        const int ns = b.kind == static_cast<u32>(BlockKind::Jump) ? 1
                       : (b.kind == static_cast<u32>(BlockKind::Cond) || b.kind == static_cast<u32>(BlockKind::CheckBit)) ? 2
                                                                                                                         : 0;
        for (int s = 0; s < ns; ++s) {
            const int t = block_of_pc_index[bi * 2 + s];
            if (t >= 0 && flags_live_in[t]) {
                live = true;
            }
        }
        bool seen_set = false;
        for (u32 k = n; k-- > 0;) {
            const InstRec& i = fn.insts[base + k];
            switch (static_cast<Op>(i.opcode)) {
            case Op::A64SetNZCV:
                if (!seen_set && can_sink_cond && !live_internal && (l0 || l1) && i.args[0].kind == 1) {
                    const InstRec& src_p = fn.insts[i.args[0].ref];
                    if (src_p.opcode == O(Op::GetNZCVFromOp) && src_p.args[0].kind == 1 &&
                        src_p.args[0].ref == static_cast<u32>(f.term_src)) {
                        sink_term_nzcv = true;
                        sink_live0 = l0;
                        sink_live1 = l1;
                        live_after[k] = false;
                        live = false;
                        live_internal = false;
                        seen_set = true;
                        break;
                    }
                }
                seen_set = true;
                live_after[k] = live;
                live = false;
                live_internal = false;
                break;
            case Op::A64SetNZCVRaw:
                seen_set = true;
                live_after[k] = live;
                live = false;
                live_internal = false;
                break;
            case Op::A64GetNZCVRaw: case Op::A64GetCFlag: case Op::A64CallSupervisor: case Op::A64ExceptionRaised:
                live = true;
                live_internal = true;
                break;
            case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV:
                if (!f.fused[k] && i.args[0].imm < 14) {
                    live = true;
                    live_internal = true;
                }
                break;
            default:
                break;
            }
        }
    }
    // pseudo values needed (reverse)
    for (u32 k = n; k-- > 0;) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        if (o == O(Op::A64SetNZCV) && live_after[k] && i.args[0].kind == 1) {
            needed[i.args[0].ref - base] = true;
        } else if (o == O(Op::ConditionalSelectNZCV) && needed[k]) {
            for (int a = 1; a < 3; ++a) {
                if (i.args[a].kind == 1) {
                    needed[i.args[a].ref - base] = true;
                }
            }
        } else if (o == O(Op::GetCFlagFromNZCV) && i.uses > 0 && i.args[0].kind == 1) {
            needed[i.args[0].ref - base] = true;
        } else if ((o == O(Op::GetCarryFromOp) || o == O(Op::GetOverflowFromOp)) && i.uses > 0) {
            needed[k] = true;
        }
    }
    for (auto& v : pseudo_of) {
        v.erase(std::remove_if(v.begin(), v.end(), [&](u32 p) { return !needed[p - base]; }), v.end());
    }

    // XMM class for U32/U64 values (reverse: consumers first)
    std::vector<std::vector<u32>> users(n);
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        if (i.opcode == O(Op::Identity) || i.opcode == O(Op::Void)) {
            continue;
        }
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1 && i.args[a].ref >= base && i.args[a].ref < base + n) {
                users[i.args[a].ref - base].push_back(base + k);
            }
        }
    }
    const auto is_xmm_src_op = [&](u32 ref) -> bool {
        if (ref < base || ref >= base + n) return false;
        const InstRec& ri = fn.insts[ref];
        const u16 ro = ri.opcode;
        return IsFpScalar(ro) || ro == O(Op::FPDoubleToSingle) || ro == O(Op::FPSingleToDouble) ||
               ro == O(Op::FPFixedU32ToSingle) || ro == O(Op::FPFixedS32ToSingle) ||
               ro == O(Op::A64ReadMemory32) || ro == O(Op::A64ReadMemory64) ||
               ro == O(Op::A64GetS) || ro == O(Op::A64GetD) || ro == O(Op::A64GetQ) ||
               ((ro == O(Op::VectorGetElement32) || ro == O(Op::VectorGetElement64)) && ri.args[1].imm == 0) ||
               ro == O(Op::ConditionalSelect32) || ro == O(Op::ConditionalSelect64);
    };
    for (u32 k = n; k-- > 0;) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        if (!(i.type & (kU32 | kU64))) {
            continue;
        }
        bool producer = IsFpScalar(o) || o == O(Op::FPDoubleToSingle) || o == O(Op::FPSingleToDouble) || o == O(Op::FPFixedU32ToSingle) ||
                        o == O(Op::FPFixedS32ToSingle) || o == O(Op::FPFixedU32ToDouble) || o == O(Op::FPFixedS32ToDouble) ||
                        o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedS64ToSingle) || o == O(Op::FPFixedU64ToDouble) ||
                        o == O(Op::FPFixedS64ToDouble) || o == O(Op::FPNeg32) || o == O(Op::FPNeg64) ||
                        o == O(Op::FPAbs32) || o == O(Op::FPAbs64) || o == O(Op::FPSqrt32) || o == O(Op::FPSqrt64) ||
                        o == O(Op::FPMin32) || o == O(Op::FPMin64) || o == O(Op::FPMax32) || o == O(Op::FPMax64) ||
                        o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) || o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64) ||
                        o == O(Op::A64ReadMemory32) || o == O(Op::A64ReadMemory64) ||
                        (o == O(Op::A64GetX) && gpr_xmm_pin[GuestGprOf(i)] >= 0 && gpr_xmm_lane[GuestGprOf(i)] == 0) ||
                        ((o == O(Op::VectorGetElement32) || o == O(Op::VectorGetElement64)) && i.args[1].imm == 0);
        if (o == O(Op::ConditionalSelect32) || o == O(Op::ConditionalSelect64)) {
            const bool s1_ref = i.args[1].kind == 1 && is_xmm_src_op(i.args[1].ref);
            const bool s2_ref = i.args[2].kind == 1 && is_xmm_src_op(i.args[2].ref);
            const bool s1_ok = s1_ref || i.args[1].kind == 2;
            const bool s2_ok = s2_ref || i.args[2].kind == 2;
            producer = s1_ok && s2_ok && (s1_ref || s2_ref);
        }
        if (o == O(Op::ZeroExtendWordToLong) && i.args[0].kind == 1) {
            const u32 a = i.args[0].ref;
            const u16 ao = fn.insts[a].opcode;
            producer = IsFpScalar(ao) || ao == O(Op::FPDoubleToSingle) || ao == O(Op::FPFixedU32ToSingle) || ao == O(Op::FPFixedS32ToSingle) ||
                       ao == O(Op::A64ReadMemory32) || (ao == O(Op::VectorGetElement32) && fn.insts[a].args[1].imm == 0);
        }
        if (!producer || users[k].empty()) {
            continue;
        }
        bool ok = true;
        for (u32 u : users[k]) {
            const InstRec& ui = fn.insts[u];
            const u16 uo = ui.opcode;
            const bool fp_in = IsFpScalar(uo) || uo == O(Op::FPCompare32) || uo == O(Op::FPCompare64) ||
                               uo == O(Op::FPNeg32) || uo == O(Op::FPNeg64) || uo == O(Op::FPAbs32) || uo == O(Op::FPAbs64) ||
                               uo == O(Op::FPSqrt32) || uo == O(Op::FPSqrt64) ||
                               uo == O(Op::FPMin32) || uo == O(Op::FPMin64) || uo == O(Op::FPMax32) || uo == O(Op::FPMax64) ||
                               uo == O(Op::FPMinNumeric32) || uo == O(Op::FPMinNumeric64) || uo == O(Op::FPMaxNumeric32) || uo == O(Op::FPMaxNumeric64) ||
                               uo == O(Op::FPDoubleToSingle) || uo == O(Op::FPSingleToDouble) ||
                               uo == O(Op::FPSingleToFixedS32) || uo == O(Op::FPSingleToFixedS64) ||
                               uo == O(Op::FPSingleToFixedU32) || uo == O(Op::FPSingleToFixedU64) ||
                               uo == O(Op::FPDoubleToFixedS32) || uo == O(Op::FPDoubleToFixedS64) ||
                               uo == O(Op::FPDoubleToFixedU32) || uo == O(Op::FPDoubleToFixedU64) ||
                               uo == O(Op::ZeroExtendLongToQuad) || uo == O(Op::A64SetD) || uo == O(Op::A64SetS) ||
                               (uo == O(Op::A64SetX) && gpr_xmm_pin[GuestGprOf(ui)] >= 0 && gpr_xmm_partner[GuestGprOf(ui)] < 0) ||
                               ((uo == O(Op::A64WriteMemory32) || uo == O(Op::A64WriteMemory64)) && ui.args[2].kind == 1 && ui.args[2].ref == base + k &&
                                ui.args[1].ref != base + k);
            const bool zx = uo == O(Op::ZeroExtendWordToLong) && xmm_class[u - base];
            const bool vset = ((uo == O(Op::VectorSetElement32) || uo == O(Op::VectorSetElement64)) && ui.args[0].ref != base + k) ||
                              uo == O(Op::VectorBroadcast32) || uo == O(Op::VectorBroadcast64);
            const bool csel = (uo == O(Op::ConditionalSelect32) || uo == O(Op::ConditionalSelect64)) && xmm_class[u - base];
            if (!(fp_in || zx || vset || csel)) {
                ok = false;
                break;
            }
        }
        xmm_class[k] = ok;
    }

    // Address folding (Add64/Sub64 with imm32 -> [r14 + base + disp]), fused CheckBit
    // (TestBit / IsZero -> branch), and known zero-extended bit widths.
    addr_fold.assign(n, AddrFold{});
    addr_folded_only.assign(n, false);
    zext_bits.assign(n, 64);
    checkbit_fused = -1;

    const auto mem_bytes = [](u16 op, bool& is_read, bool& is_write) -> int {
        is_read = false;
        is_write = false;
        switch (static_cast<Op>(op)) {
        case Op::A64ReadMemory8: is_read = true; return 1;
        case Op::A64ReadMemory16: is_read = true; return 2;
        case Op::A64ReadMemory32: is_read = true; return 4;
        case Op::A64ReadMemory64: is_read = true; return 8;
        case Op::A64ReadMemory128: is_read = true; return 16;
        case Op::A64WriteMemory8: is_write = true; return 1;
        case Op::A64WriteMemory16: is_write = true; return 2;
        case Op::A64WriteMemory32: is_write = true; return 4;
        case Op::A64WriteMemory64: is_write = true; return 8;
        case Op::A64WriteMemory128: is_write = true; return 16;
        default: return 0;
        }
    };

    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        // Identify pure Add64/Sub64(base_ref, imm32) eligible for [r14 + base + disp32]
        if ((o == O(Op::Add64) || o == O(Op::Sub64)) && pseudo_of[k].empty() && i.args[0].kind == 1 && i.args[1].kind == 2 &&
            i.args[2].kind == 2) {
            const bool is_sub = o == O(Op::Sub64);
            const u64 cin = i.args[2].imm;
            if ((!is_sub && cin == 0) || (is_sub && cin == 1)) {
                const u32 bref = i.args[0].ref;
                const s64 raw = static_cast<s64>(i.args[1].imm);
                const s64 disp = is_sub ? -raw : raw;
                if (bref >= base && bref < base + n && disp >= INT32_MIN && disp <= INT32_MAX && !(is_sub && raw == INT64_MIN)) {
                    addr_fold[k] = AddrFold{bref, static_cast<s32>(disp)};
                }
            }
        }
        // Known zero-extended bit widths produced in GPRs on x86-64
        switch (static_cast<Op>(o)) {
        case Op::A64ReadMemory8:
        case Op::ZeroExtendByteToWord:
        case Op::ZeroExtendByteToLong:
            zext_bits[k] = 8;
            break;
        case Op::A64ReadMemory16:
        case Op::ZeroExtendHalfToWord:
        case Op::ZeroExtendHalfToLong:
            zext_bits[k] = 16;
            break;
        case Op::A64GetW:
            if (gpr_pin[GuestGprOf(i)] < 0) {
                zext_bits[k] = 32;  // unpinned load uses 32-bit mov
            }
            break;
        case Op::A64ReadMemory32:
        case Op::ZeroExtendWordToLong:
        case Op::Add32: case Op::Sub32: case Op::And32: case Op::Or32: case Op::Eor32: case Op::AndNot32: case Op::Not32:
        case Op::Mul32: case Op::LogicalShiftLeft32: case Op::LogicalShiftRight32: case Op::ArithmeticShiftRight32:
        case Op::RotateRight32: case Op::LogicalShiftLeftMasked32: case Op::LogicalShiftRightMasked32:
        case Op::ArithmeticShiftRightMasked32: case Op::ByteReverseWord: case Op::CountLeadingZeros32:
        case Op::ExtractRegister32: case Op::IsZero32: case Op::IsZero64: case Op::TestBit:
        case Op::A64GetNZCVRaw: case Op::A64GetCFlag: case Op::NZCVFromPackedFlags: case Op::GetCFlagFromNZCV:
        case Op::MostSignificantWord: case Op::MostSignificantBit: case Op::FPSingleToFixedS32:
            zext_bits[k] = 32;
            break;
        default:
            break;
        }
    }

    // Determine which Add64/Sub64 values have ALL uses folded into memory operands and extend base liveness.
    for (u32 k = 0; k < n; ++k) {
        if (addr_fold[k].base_ref == ~0u || users[k].empty()) {
            continue;
        }
        bool all_folded = true;
        if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 && fn.insts[b.term_value].args[0].ref == base + k) {
            all_folded = false;
        }
        if (f.term_fused && f.term_src == static_cast<s32>(base + k)) {
            all_folded = false;
        }
        for (u32 u : users[k]) {
            const InstRec& ui = fn.insts[u];
            bool is_r = false, is_w = false;
            const int bytes = mem_bytes(ui.opcode, is_r, is_w);
            const bool folded_here = (is_r || is_w) && ui.args[1].kind == 1 && ui.args[1].ref == base + k &&
                                     !(is_w && ui.args[2].kind == 1 && ui.args[2].ref == base + k) &&
                                     CanFoldMem(ui, addr_fold[k].disp, bytes, is_w);
            if (folded_here) {
                use(addr_fold[k].base_ref, static_cast<int>(u - base));
            } else {
                all_folded = false;
            }
        }
        if (all_folded) {
            addr_folded_only[k] = true;
        }
    }

    // Fuse TestBit / IsZero32 / IsZero64 directly into BlockKind::CheckBit terminal.
    if (b.kind == static_cast<u32>(BlockKind::CheckBit) && b.term_value != ~0u) {
        const InstRec& tv = fn.insts[b.term_value];
        if (tv.args[0].kind == 1) {
            const u32 cref = tv.args[0].ref;
            if (cref >= base && cref < base + n && users[cref - base].size() == 1) {
                const InstRec& ci = fn.insts[cref];
                const u16 co = ci.opcode;
                if (co == O(Op::IsZero32) || co == O(Op::IsZero64) || (co == O(Op::TestBit) && ci.args[1].kind == 2)) {
                    checkbit_fused = static_cast<s32>(cref);
                    if (ci.args[0].kind == 1) {
                        use(ci.args[0].ref, static_cast<int>(n));
                    }
                }
            }
        }
    }

    // Check if Cond terminal's fused Add/Sub can update a pinned GPR in place and leave RFLAGS live for the branch
    // (e.g. `SUBS X2, X2, #0x40; B.HI loop` -> `sub rsi, 0x40; ja loop`).
    term_flags_live = false;
    inplace_pin.assign(n, -1);
    lea_pin.assign(n, -1);
    direct_pin_gpr.assign(n, -1);
    direct_pin_q.assign(n, -1);
    mem64_to_xmm_gpr.assign(n, -1);
    ldp_pair.assign(n, LdpPair{});
    stp_pair.assign(n, StpPair{});
    ldp_mem_pair.assign(n, MemGprPair{});
    stp_mem_pair.assign(n, MemGprPair{});
    skip_inst.assign(n, false);
    sunk_add_at_set.assign(n, -1);
    skip_set.assign(n, false);
    realias_set.assign(n, false);
    fp_mem_fold.assign(n, FpMemFold{});
    checkbit_mem_gpr = -1;
    checkbit_mem_wide = false;
    checkbit_src_ref = ~0u;
    cmp_mem_arg0.assign(n, -1);
    cmp_mem_arg1.assign(n, -1);
    if (checkbit_fused >= 0) {
        const InstRec& ci = fn.insts[static_cast<u32>(checkbit_fused)];
        const u16 co = ci.opcode;
        if (ci.args[0].kind == 1) {
            u32 gref = ci.args[0].ref;
            u32 mid_wrap = ~0u;
            if (gref >= base && gref < base + n && users[gref - base].size() == 1 &&
                (b.term_value == ~0u || fn.insts[b.term_value].args[0].kind != 1 || fn.insts[b.term_value].args[0].ref != gref)) {
                const InstRec& wi = fn.insts[gref];
                if ((wi.opcode == O(Op::ZeroExtendWordToLong) || wi.opcode == O(Op::LeastSignificantWord)) &&
                    wi.args[0].kind == 1 && wi.args[0].ref >= base && wi.args[0].ref < base + n) {
                    mid_wrap = gref;
                    gref = wi.args[0].ref;
                }
            }
            if (gref >= base && gref < base + n && users[gref - base].size() == 1 &&
                (b.term_value == ~0u || fn.insts[b.term_value].args[0].kind != 1 || fn.insts[b.term_value].args[0].ref != gref)) {
                const InstRec& gi = fn.insts[gref];
                const bool is_gw = gi.opcode == O(Op::A64GetW);
                const bool is_gx = gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP);
                const int gg = (is_gw || is_gx) ? GuestGprOf(gi) : -1;
                const bool wrapped32 = (mid_wrap != ~0u);
                const bool width_ok = (co == O(Op::IsZero32)) ? (is_gw || is_gx)
                                    : (co == O(Op::IsZero64)) ? (!wrapped32 && is_gx)
                                                              : (ci.args[1].imm < 32 ? (is_gw || is_gx) : (!wrapped32 && is_gx));
                if (gg >= 0 && gpr_pin[gg] < 0 && gpr_xmm_pin[gg] < 0 && width_ok) {
                    bool clobbered = false;
                    for (u32 j = gref - base + 1; j < n; ++j) {
                        const InstRec& mid = fn.insts[base + j];
                        if (IsGuestWrite(mid) && GuestGprOf(mid) == gg) {
                            clobbered = true;
                            break;
                        }
                    }
                    if (!clobbered) {
                        checkbit_mem_gpr = static_cast<s8>(gg);
                        checkbit_mem_wide = (co == O(Op::IsZero64));
                        skip_inst[gref - base] = true;
                        if (mid_wrap != ~0u) {
                            skip_inst[mid_wrap - base] = true;
                        }
                    }
                } else if (mid_wrap != ~0u && (co == O(Op::IsZero32) || (co == O(Op::TestBit) && ci.args[1].imm < 32))) {
                    // Unwrap ZeroExtendWordToLong/LeastSignificantWord for pinned GPRs too (`test r10d, imm`)
                    skip_inst[mid_wrap - base] = true;
                    checkbit_src_ref = gref;
                    use(gref, static_cast<int>(n));
                }
            }
        }
    }
    if (b.kind == static_cast<u32>(BlockKind::Cond) && f.term_fused && b.cond < 14 && f.term_src >= static_cast<s32>(base)) {
        const u32 tk = static_cast<u32>(f.term_src) - base;
        const InstRec& ti = fn.insts[base + tk];
        const u16 to = ti.opcode;
        const bool is_sub = to == O(Op::Sub32) || to == O(Op::Sub64);
        const bool is_add = to == O(Op::Add32) || to == O(Op::Add64);
        const bool is_w = (ti.type & kU64) != 0;
        const bool neutral = ti.args[2].kind == 2 && ((is_sub && ti.args[2].imm == 1) || (is_add && ti.args[2].imm == 0));
        if ((is_sub || is_add) && neutral && pseudo_of[tk].empty() && ti.args[0].kind == 1) {
            u32 u_set = ~0u;
            int non_pseudo_users = 0;
            for (u32 u : users[tk]) {
                if (IsPseudo(fn.insts[u].opcode)) continue;
                ++non_pseudo_users;
                u_set = u;
            }
            bool tail_clean = (non_pseudo_users == 1 && u_set > base + tk && u_set < base + n);
            for (u32 j = tk + 1; tail_clean && j < n; ++j) {
                if (base + j == u_set) continue;
                const u16 jo = fn.insts[base + j].opcode;
                const bool noop = jo == O(Op::Void) || jo == O(Op::Identity) || jo == O(Op::GetNZCVFromOp) ||
                                  jo == O(Op::A64SetPC) || jo == O(Op::A64SetCheckBit) || jo == O(Op::PushRSB) ||
                                  (jo == O(Op::A64SetNZCV) && !live_after[j]);
                if (!noop) {
                    tail_clean = false;
                }
            }
            const u32 a0 = ti.args[0].ref;
            if (tail_clean && a0 >= base && a0 < base + tk) {
                bool a0_only_up_to_tk = true;
                for (u32 u : users[a0 - base]) {
                    if (u > base + tk) a0_only_up_to_tk = false;
                }
                if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 && fn.insts[b.term_value].args[0].ref == a0) {
                    a0_only_up_to_tk = false;
                }
                for (u32 j = tk + 1; j < n; ++j) {
                    if (f.fused[j] && f.src[j] == static_cast<s32>(base + tk)) a0_only_up_to_tk = false;
                }
                const InstRec& gi = fn.insts[a0];
                const InstRec& si = fn.insts[u_set];
                const int gg = GuestGprOf(gi);
                const bool get_ok = is_w ? (gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP))
                                         : (gi.opcode == O(Op::A64GetW) || gi.opcode == O(Op::A64GetX));
                const bool set_ok = is_w ? (si.opcode == O(Op::A64SetX) || si.opcode == O(Op::A64SetSP))
                                         : (si.opcode == O(Op::A64SetW));
                if (a0_only_up_to_tk && gg >= 0 && gpr_pin[gg] >= 0 && get_ok && set_ok && GuestGprOf(si) == gg) {
                    bool clobbered = false;
                    for (u32 j = a0 - base + 1; j < tk; ++j) {
                        const InstRec& mid = fn.insts[base + j];
                        if (IsGuestWrite(mid) && GuestGprOf(mid) == gg) {
                            clobbered = true;
                            break;
                        }
                    }
                    if (!clobbered) {
                        term_flags_live = true;
                        last[a0 - base] = static_cast<int>(tk);
                        inplace_pin[tk] = static_cast<s8>(gg);
                        skip_set[u_set - base] = true;
                    }
                }
            }
        }
    }

    // aliasing of pinned guest registers: no write of the register before the value's last use
    const auto scalar_only_users = [&](u32 k, bool is_64) -> bool {
        if (users[k].empty()) {
            return false;
        }
        for (u32 u : users[k]) {
            const InstRec& ui = fn.insts[u];
            const u16 uo = ui.opcode;
            const bool ok_u = IsFpScalar(uo) || uo == O(Op::FPDoubleToSingle) || uo == O(Op::FPSingleToDouble) ||
                              uo == O(Op::FPSingleToFixedS32) ||
                              (is_64 ? (uo == O(Op::A64SetD) ||
                                        (uo == O(Op::ConditionalSelect64) && xmm_class[u - base]) ||
                                        (uo == O(Op::A64WriteMemory64) && ui.args[2].kind == 1 && ui.args[2].ref == base + k &&
                                         ui.args[1].ref != base + k) ||
                                        (uo == O(Op::VectorGetElement64) && ui.args[1].imm == 0))
                                     : (uo == O(Op::A64SetS) ||
                                        (uo == O(Op::ConditionalSelect32) && xmm_class[u - base]) ||
                                        (uo == O(Op::A64WriteMemory32) && ui.args[2].kind == 1 && ui.args[2].ref == base + k &&
                                         ui.args[1].ref != base + k) ||
                                        (uo == O(Op::VectorGetElement32) && ui.args[1].imm == 0)));
            if (!ok_u) {
                return false;
            }
        }
        return true;
    };
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        int host = -1;
        bool is_q = false;
        if ((o == O(Op::A64GetX) || o == O(Op::A64GetW) || o == O(Op::A64GetSP))) {
            const int g = GuestGprOf(i);
            if (gpr_pin[g] >= 0) {
                host = gpr_pin[g];
            } else if (o == O(Op::A64GetX) && gpr_xmm_pin[g] >= 0) {
                host = gpr_xmm_pin[g];
            }
        } else if (o == O(Op::A64GetQ)) {
            host = q_pin[i.args[0].imm];
            is_q = true;
        } else if (o == O(Op::A64GetD) && q_pin[i.args[0].imm] >= 0 && scalar_only_users(k, true)) {
            host = q_pin[i.args[0].imm];
            is_q = true;
        } else if (o == O(Op::A64GetS) && q_pin[i.args[0].imm] >= 0 && scalar_only_users(k, false)) {
            host = q_pin[i.args[0].imm];
            is_q = true;
        }
        if (host < 0) {
            continue;
        }
        bool ok = true;
        for (int j = static_cast<int>(k) + 1; j <= last[k] && j < static_cast<int>(n); ++j) {
            const InstRec& w = fn.insts[base + j];
            if (!IsGuestWrite(w)) {
                continue;
            }
            if (is_q ? GuestQOf(w) == static_cast<int>(i.args[0].imm) : GuestGprOf(w) == GuestGprOf(i)) {
                ok = false;
                break;
            }
        }
        alias_ok[k] = ok;
    }

    // XMM zero-extension widths, redundant ZeroExtendLongToQuad/VectorZeroUpper, constant zero vectors,
    // direct in-place/LEA Add/Sub updates on pinned GPRs, VectorSetElement32 vinsertps fusion, and re-aliasing after SetX/W/Q.
    xmm_zext_bits.assign(n, 128);
    skip_xmm_zext.assign(n, false);
    is_zero_vec.assign(n, false);
    vec_elem_fold.assign(n, VecElemFold{});
    skip_vec_op.assign(n, false);
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        switch (static_cast<Op>(o)) {
        case Op::A64ReadMemory32:
            if (xmm_class[k]) xmm_zext_bits[k] = 32;
            break;
        case Op::A64GetS:
            if (!alias_ok[k]) xmm_zext_bits[k] = 32;
            break;
        case Op::FPFixedU32ToSingle:
        case Op::FPFixedS32ToSingle:
        case Op::ZeroExtendWordToLong:
            if (xmm_class[k]) xmm_zext_bits[k] = 32;
            break;
        case Op::A64ReadMemory64:
            if (xmm_class[k]) xmm_zext_bits[k] = 64;
            if (skip_inst[k]) break;
            // Direct solo load into an unpaired XMM-backed GPR pin
            for (u32 u : users[k]) {
                const InstRec& ui = fn.insts[u];
                if (ui.opcode != O(Op::A64SetX) || skip_set[u - base]) continue;
                const int gg = GuestGprOf(ui);
                if (gg < 0 || gpr_xmm_pin[gg] < 0 || gpr_xmm_partner[gg] >= 0) continue;
                bool ok = true;
                for (u32 j = 0; ok && j < k; ++j) {
                    if (last[j] <= static_cast<int>(k)) continue;
                    const InstRec& pj = fn.insts[base + j];
                    if ((pj.opcode == O(Op::A64GetX) && GuestGprOf(pj) == gg && alias_ok[j]) ||
                        mem64_to_xmm_gpr[j] == gg) {
                        ok = false;
                    }
                }
                for (u32 j = k + 1; ok && j < u - base; ++j) {
                    if (GuestGprOf(fn.insts[base + j]) == gg) {
                        ok = false;
                        break;
                    }
                }
                for (int j = static_cast<int>(k) + 1; ok && j <= last[k] && j < static_cast<int>(n); ++j) {
                    if (base + static_cast<u32>(j) == u) continue;
                    const InstRec& w = fn.insts[base + j];
                    if (IsGuestWrite(w) && GuestGprOf(w) == gg) {
                        ok = false;
                    }
                }
                if (ok) {
                    mem64_to_xmm_gpr[k] = static_cast<s8>(gg);
                    skip_set[u - base] = true;
                    break;
                }
            }
            break;
        case Op::A64GetD:
            if (!alias_ok[k]) xmm_zext_bits[k] = 64;
            break;
        case Op::FPAdd64: case Op::FPSub64: case Op::FPMul64: case Op::FPDiv64: case Op::FPMulAdd64: case Op::FPMulSub64:
            // strict lowering: the result's upper half comes from operand 0 (VEX scalar op, or the
            // FMA accumulator copied from it); the NaN cold path reloads it with vmovq
            if (!opts.fast_nan && xmm_class[k] && i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + k &&
                xmm_zext_bits[i.args[0].ref - base] <= 64) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::ZeroExtendLongToQuad:
            xmm_zext_bits[k] = 64;
            if (i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + n) {
                const u32 r0 = i.args[0].ref - base;
                if (xmm_zext_bits[r0] <= 64 || scalar_only_users(k, true)) {
                    skip_xmm_zext[k] = true;
                }
            }
            break;
        case Op::VectorZeroUpper:
            xmm_zext_bits[k] = 64;
            if (i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + n) {
                const u32 r0 = i.args[0].ref - base;
                bool low64_only = !users[k].empty();
                for (u32 u : users[k]) {
                    const InstRec& ui = fn.insts[u];
                    const u16 uo = ui.opcode;
                    const bool ok_u = (uo == O(Op::VectorBroadcastElement32) && ui.args[1].imm <= 1) ||
                                      (uo == O(Op::VectorBroadcastElement64) && ui.args[1].imm == 0) ||
                                      (uo == O(Op::VectorGetElement32) && ui.args[1].imm <= 1) ||
                                      (uo == O(Op::VectorGetElement64) && ui.args[1].imm == 0);
                    // not VectorZeroUpper: that user may be skipped in turn, trusting this one
                    if (!ok_u) {
                        low64_only = false;
                        break;
                    }
                }
                if (xmm_zext_bits[r0] <= 64 || low64_only) {
                    skip_xmm_zext[k] = true;
                }
            }
            break;
        case Op::ZeroVector:
            is_zero_vec[k] = true;
            xmm_zext_bits[k] = 32;
            break;
        case Op::VectorBroadcast32:
        case Op::VectorBroadcast64:
            if (i.args[0].kind == 2 && i.args[0].imm == 0) {
                is_zero_vec[k] = true;
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::VectorOr:
        case Op::VectorAnd:
            if (i.args[0].kind == 1 && i.args[1].kind == 1 && i.args[0].ref == i.args[1].ref &&
                IsZeroVec(i.args[0].ref)) {
                is_zero_vec[k] = true;
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64: {
            if (inplace_pin[k] >= 0) break;  // already claimed by term_flags_live
            const bool is_sub = o == O(Op::Sub32) || o == O(Op::Sub64);
            const bool is_w = (i.type & kU64) != 0;
            const bool neutral = i.args[2].kind == 2 && ((is_sub && i.args[2].imm == 1) || (!is_sub && i.args[2].imm == 0));
            if (pseudo_of[k].empty() && neutral && !addr_folded_only[k] && i.args[0].kind == 1 &&
                !users[k].empty() && f.term_src != static_cast<s32>(base + k)) {
                bool used_by_fusion = false;
                for (u32 j = 0; j < n; ++j) {
                    if (f.fused[j] && f.src[j] == static_cast<s32>(base + k)) {
                        used_by_fusion = true;
                        break;
                    }
                }
                const u32 a0 = i.args[0].ref;
                if (!used_by_fusion && a0 >= base && a0 < base + k) {
                    const InstRec& gi = fn.insts[a0];
                    const bool get_ok = is_w ? (gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP))
                                             : (gi.opcode == O(Op::A64GetW) || gi.opcode == O(Op::A64GetX));
                    // Case 1: immediate Set at k+1 (supports extra forwarded users via aliasing when sgg stays unoverwritten)
                    if (k + 1 < n && !skip_set[k + 1]) {
                        const InstRec& si = fn.insts[base + k + 1];
                        const bool set_ok = is_w ? (si.opcode == O(Op::A64SetX) || si.opcode == O(Op::A64SetSP))
                                                 : (si.opcode == O(Op::A64SetW));
                        const int va = si.opcode == O(Op::A64SetSP) ? 0 : 1;
                        const int sgg = (set_ok && si.args[va].kind == 1 && si.args[va].ref == base + k) ? GuestGprOf(si) : -1;
                        if (sgg >= 0 && gpr_pin[sgg] >= 0) {
                            bool alias_after_ok = true;
                            for (int j = static_cast<int>(k) + 2; j <= last[k] && j < static_cast<int>(n); ++j) {
                                const InstRec& wr = fn.insts[base + j];
                                if (IsGuestWrite(wr) && GuestGprOf(wr) == sgg) {
                                    alias_after_ok = false;
                                    break;
                                }
                            }
                            if (alias_after_ok) {
                                if (last[a0 - base] == static_cast<int>(k) && get_ok && GuestGprOf(gi) == sgg) {
                                    bool clobbered = false;
                                    for (u32 j = a0 - base + 1; j < k; ++j) {
                                        const InstRec& mid = fn.insts[base + j];
                                        if (IsGuestWrite(mid) && GuestGprOf(mid) == sgg) {
                                            clobbered = true;
                                            break;
                                        }
                                    }
                                    if (!clobbered) {
                                        inplace_pin[k] = static_cast<s8>(sgg);
                                        skip_set[k + 1] = true;
                                        break;
                                    }
                                }
                                // Direct LEA into pinned destination register (e.g. `lea rbp, [rbx + 0x10]`)
                                const bool can_lea_imm = FitsImm32(i, 1, is_w) && (!is_sub || static_cast<s64>(Imm(i, 1)) != INT64_MIN);
                                const bool can_lea_reg = !is_sub && i.args[1].kind == 1;
                                if (can_lea_imm || can_lea_reg) {
                                    lea_pin[k] = static_cast<s8>(sgg);
                                    skip_set[k + 1] = true;
                                    break;
                                }
                            }
                        }
                    }
                    // Case 2: single-use Add/Sub(Get(gg), imm) sunk directly to Set(gg)
                    if (users[k].size() == 1 && users[k][0] > base + k + 1) {
                        const u32 u = users[k][0];
                        const InstRec& si = fn.insts[u];
                        const bool set_ok = is_w ? (si.opcode == O(Op::A64SetX) || si.opcode == O(Op::A64SetSP))
                                                 : (si.opcode == O(Op::A64SetW));
                        const int sgg = set_ok ? GuestGprOf(si) : -1;
                        if (sgg >= 0 && gpr_pin[sgg] >= 0 && get_ok && GuestGprOf(gi) == sgg &&
                            FitsImm32(i, 1, is_w) && last[a0 - base] < static_cast<int>(u - base)) {
                            bool clobbered = false;
                            for (u32 j = a0 - base + 1; j < u - base; ++j) {
                                const InstRec& mid = fn.insts[base + j];
                                if (IsGuestWrite(mid) && GuestGprOf(mid) == sgg) {
                                    clobbered = true;
                                    break;
                                }
                            }
                            if (!clobbered) {
                                skip_inst[k] = true;
                                sunk_add_at_set[u - base] = static_cast<s32>(base + k);
                            }
                        }
                    }
                }
            }
            break;
        }
        case Op::A64SetX: case Op::A64SetW: case Op::A64SetSP: {
            if (skip_set[k]) break;
            const int gg = GuestGprOf(i);
            const int va = o == O(Op::A64SetSP) ? 0 : 1;
            const bool word = o == O(Op::A64SetW);
            if (gg >= 0 && (gpr_pin[gg] >= 0 || gpr_xmm_pin[gg] >= 0) && i.args[va].kind == 1) {
                const u32 vref = i.args[va].ref;
                if (vref >= base && vref < base + n && last[vref - base] > static_cast<int>(k) &&
                    (!word || zext_bits[vref - base] <= 32)) {
                    bool ok = true;
                    for (int j = static_cast<int>(k) + 1; j <= last[vref - base] && j < static_cast<int>(n); ++j) {
                        const InstRec& wr = fn.insts[base + j];
                        if ((IsGuestWrite(wr) && GuestGprOf(wr) == gg) || mem64_to_xmm_gpr[j] == gg) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        realias_set[k] = true;
                    }
                }
            }
            break;
        }
        case Op::A64SetQ: {
            const int q = static_cast<int>(Imm(i, 0));
            if (q_pin[q] >= 0 && i.args[1].kind == 1) {
                const u32 vref = i.args[1].ref;
                if (vref >= base && vref < base + n && !is_zero_vec[vref - base] && last[vref - base] > static_cast<int>(k)) {
                    bool ok = true;
                    for (int j = static_cast<int>(k) + 1; j <= last[vref - base] && j < static_cast<int>(n); ++j) {
                        const InstRec& wr = fn.insts[base + j];
                        if (IsGuestWrite(wr) && GuestQOf(wr) == q) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        realias_set[k] = true;
                    }
                }
            }
            break;
        }
        case Op::VectorSetElement32: {
            if (i.args[2].kind == 1) {
                const u32 gref = i.args[2].ref;
                if (gref >= base && gref < base + n && fn.insts[gref].opcode == O(Op::VectorGetElement32) &&
                    users[gref - base].size() == 1 && fn.insts[gref].args[0].kind == 1) {
                    u32 vref = fn.insts[gref].args[0].ref;
                    u8 slane = static_cast<u8>(fn.insts[gref].args[1].imm);
                    // Unwrap skipped VectorZeroUpper (already aliased) and single-use VectorBroadcastElement32
                    if (vref >= base && vref < base + n && fn.insts[vref].opcode == O(Op::VectorZeroUpper) &&
                        skip_xmm_zext[vref - base] && users[vref - base].size() == 1 && fn.insts[vref].args[0].kind == 1) {
                        const u32 zv = fn.insts[vref].args[0].ref;
                        if (zv >= base && zv < base + n && fn.insts[zv].opcode == O(Op::VectorBroadcastElement32) &&
                            users[zv - base].size() == 1 && fn.insts[zv].args[0].kind == 1) {
                            const u32 sv = fn.insts[zv].args[0].ref;
                            if (sv >= base && sv < base + n) {
                                skip_vec_op[vref - base] = true;
                                skip_vec_op[zv - base] = true;
                                skip_vec_op[gref - base] = true;
                                vec_elem_fold[k] = VecElemFold{sv, static_cast<u8>(fn.insts[zv].args[1].imm)};
                                use(sv, static_cast<int>(k));
                                break;
                            }
                        }
                    }
                    if (vref >= base && vref < base + n && fn.insts[vref].opcode == O(Op::VectorBroadcastElement32) &&
                        users[vref - base].size() == 1 && fn.insts[vref].args[0].kind == 1) {
                        const u32 sv = fn.insts[vref].args[0].ref;
                        if (sv >= base && sv < base + n) {
                            skip_vec_op[vref - base] = true;
                            skip_vec_op[gref - base] = true;
                            vec_elem_fold[k] = VecElemFold{sv, static_cast<u8>(fn.insts[vref].args[1].imm)};
                            use(sv, static_cast<int>(k));
                            break;
                        }
                    }
                    if (vref >= base && vref < base + n) {
                        skip_vec_op[gref - base] = true;
                        vec_elem_fold[k] = VecElemFold{vref, slane};
                        use(vref, static_cast<int>(k));
                    }
                }
            }
            break;
        }
        default:
            break;
        }
    }

    // Fold single-use unpinned A64GetX/W into dead-result Sub (CMP) memory operands ([r15 + GprOffset(gg)])
    for (u32 k = 0; k < n; ++k) {
        const InstRec& op = fn.insts[base + k];
        if (SrcOf(op) != Src::Sub) continue;
        if (last[k] != static_cast<int>(k) || inplace_pin[k] >= 0 || lea_pin[k] >= 0 || skip_inst[k]) continue;
        const bool is_w = (op.type & kU64) != 0;
        const auto try_fold_arg = [&](int arg_idx) -> int {
            if (op.args[arg_idx].kind != 1) return -1;
            const u32 gref = op.args[arg_idx].ref;
            if (gref < base || gref >= base + k || skip_inst[gref - base]) return -1;
            if (users[gref - base].size() != 1) return -1;
            if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 && fn.insts[b.term_value].args[0].ref == gref) return -1;
            if (op.args[1 - arg_idx].kind == 1 && op.args[1 - arg_idx].ref == gref) return -1;
            const InstRec& gi = fn.insts[gref];
            const bool ok_get = is_w ? (gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP))
                                     : (gi.opcode == O(Op::A64GetW) || gi.opcode == O(Op::A64GetX));
            const int gg = ok_get ? GuestGprOf(gi) : -1;
            if (gg < 0 || gpr_pin[gg] >= 0 || gpr_xmm_pin[gg] >= 0) return -1;
            const int end_pos = std::min(last[gref - base], static_cast<int>(n) - 1);
            for (int j = static_cast<int>(gref - base) + 1; j <= end_pos; ++j) {
                const InstRec& mid = fn.insts[base + j];
                if (IsGuestWrite(mid) && GuestGprOf(mid) == gg) return -1;
            }
            skip_inst[gref - base] = true;
            return gg;
        };
        if (FitsImm32(op, 1, is_w)) {
            const int gg = try_fold_arg(0);
            if (gg >= 0) cmp_mem_arg0[k] = static_cast<s8>(gg);
        } else {
            const int gg = try_fold_arg(1);
            if (gg >= 0) cmp_mem_arg1[k] = static_cast<s8>(gg);
        }
    }

    // Shared 4KB constant page-base register for immediate loads/stores/sets (e.g. fp_poly constant table)
    if (gpr_local_pin_mask == 0) {
        struct PageStat { u64 page; int count, first, last; };
        std::vector<PageStat> pages;
        const auto note_page = [&](u64 addr, int pos) {
            if (addr > 0xFFFFFFFFull) return;
            const u64 p = addr & ~0xFFFull;
            if (p == 0) return;
            for (auto& ps : pages) {
                if (ps.page == p) {
                    ++ps.count;
                    ps.last = pos;
                    return;
                }
            }
            pages.push_back(PageStat{p, 1, pos, pos});
        };
        for (u32 k = 0; k < n; ++k) {
            if (skip_inst[k]) continue;
            const InstRec& i = fn.insts[base + k];
            bool is_r = false, is_w = false;
            const int mb = mem_bytes(i.opcode, is_r, is_w);
            if ((is_r || is_w) && i.args[1].kind == 2) {
                const u64 addr = i.args[1].imm;
                if (CanFoldMem(i, static_cast<s32>(addr & 0xFFFull), mb, is_w)) {
                    note_page(addr, static_cast<int>(k));
                }
            } else if (i.opcode == O(Op::A64SetX) && !skip_set[k] && i.args[1].kind == 2 && (i.args[1].imm & 0xFFFull) == 0) {
                note_page(i.args[1].imm, static_cast<int>(k));
            }
        }
        int best = -1;
        for (int pi = 0; pi < static_cast<int>(pages.size()); ++pi) {
            if (pages[pi].count >= 3 && (best < 0 || pages[pi].count > pages[best].count)) {
                best = pi;
            }
        }
        if (best >= 0) {
            page_base_val = pages[best].page;
            page_base_first = pages[best].first;
            page_base_last = pages[best].last;
        }
    }

    // Fast-NaN: fold single-use A64ReadMemory32/64/128 directly into scalar/vector FP & FMA instructions
    if (opts.fast_nan && !opts.fastmem_traps) {
        const auto is_mem_barrier_or_write = [](u16 op) {
            switch (static_cast<Op>(op)) {
            case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32:
            case Op::A64WriteMemory64: case Op::A64WriteMemory128:
            case Op::A64CallSupervisor: case Op::A64ExceptionRaised:
            case Op::A64DataMemoryBarrier: case Op::A64DataSynchronizationBarrier:
                return true;
            default:
                return false;
            }
        };
        for (u32 k = 0; k < n; ++k) {
            if (skip_inst[k]) continue;
            const InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            u16 want_load = 0;
            int cand_args[3] = {-1, -1, -1};
            int ncand = 0;
            switch (static_cast<Op>(o)) {
            case Op::FPAdd32: case Op::FPMul32:
                want_load = O(Op::A64ReadMemory32); cand_args[0] = 1; cand_args[1] = 0; ncand = 2; break;
            case Op::FPSub32: case Op::FPDiv32:
                want_load = O(Op::A64ReadMemory32); cand_args[0] = 1; ncand = 1; break;
            case Op::FPAdd64: case Op::FPMul64:
                want_load = O(Op::A64ReadMemory64); cand_args[0] = 1; cand_args[1] = 0; ncand = 2; break;
            case Op::FPSub64: case Op::FPDiv64:
                want_load = O(Op::A64ReadMemory64); cand_args[0] = 1; ncand = 1; break;
            case Op::FPMulAdd32: case Op::FPMulSub32:
                want_load = O(Op::A64ReadMemory32); cand_args[0] = 2; cand_args[1] = 1; cand_args[2] = 0; ncand = 3; break;
            case Op::FPMulAdd64: case Op::FPMulSub64:
                want_load = O(Op::A64ReadMemory64); cand_args[0] = 2; cand_args[1] = 1; cand_args[2] = 0; ncand = 3; break;
            case Op::FPVectorAdd32: case Op::FPVectorMul32: case Op::FPVectorAdd64: case Op::FPVectorMul64:
                want_load = O(Op::A64ReadMemory128); cand_args[0] = 1; cand_args[1] = 0; ncand = 2; break;
            case Op::FPVectorSub32: case Op::FPVectorSub64:
                want_load = O(Op::A64ReadMemory128); cand_args[0] = 1; ncand = 1; break;
            case Op::FPVectorMulAdd32: case Op::FPVectorMulAdd64:
                want_load = O(Op::A64ReadMemory128); cand_args[0] = 2; cand_args[1] = 1; cand_args[2] = 0; ncand = 3; break;
            default:
                break;
            }
            if (want_load == 0) continue;
            for (int ci = 0; ci < ncand; ++ci) {
                const int a = cand_args[ci];
                if (i.args[a].kind != 1) continue;
                const u32 lref = i.args[a].ref;
                if (lref < base || lref >= base + k || skip_inst[lref - base]) continue;
                const InstRec& li = fn.insts[lref];
                if (li.opcode != want_load || users[lref - base].size() != 1) continue;
                if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 && fn.insts[b.term_value].args[0].ref == lref) continue;
                bool dup = false;
                for (int oa = 0; oa < i.nargs; ++oa) {
                    if (oa != a && i.args[oa].kind == 1 && i.args[oa].ref == lref) dup = true;
                }
                if (dup) continue;
                bool blocked = false;
                for (u32 j = lref - base + 1; j < k; ++j) {
                    if (is_mem_barrier_or_write(fn.insts[base + j].opcode)) {
                        blocked = true;
                        break;
                    }
                }
                if (blocked) continue;
                // Extend address base liveness to k
                if (li.args[1].kind == 1 && li.args[1].ref >= base && li.args[1].ref < base + n) {
                    const u32 aref = li.args[1].ref;
                    const u32 bref = addr_fold[aref - base].base_ref != ~0u ? addr_fold[aref - base].base_ref : aref;
                    use(bref, static_cast<int>(k));
                } else if (li.args[1].kind == 2 && page_base_val != 0 && (li.args[1].imm & ~0xFFFull) == page_base_val) {
                    page_base_last = std::max(page_base_last, static_cast<int>(k));
                }
                skip_inst[lref - base] = true;
                fp_mem_fold[k] = FpMemFold{lref, static_cast<s8>(a)};
                break;
            }
        }
    }

    // 128-bit LDP / STP coalescing for paired XMM-backed GPRs (e.g. memcpy LDP/STP x6,x7 .. x12,x13 -> vmovups)
    if (!xmm_gpr_pins.empty()) {
        const auto split_mem_addr = [&](const InstRec& mi) -> std::pair<u32, s64> {
            if (mi.args[1].kind != 1) return {~0u, 0};
            const u32 r = mi.args[1].ref;
            if (r >= base && r < base + n && addr_fold[r - base].base_ref != ~0u) {
                return {addr_fold[r - base].base_ref, addr_fold[r - base].disp};
            }
            if (r >= base && r < base + n) return {r, 0};
            return {~0u, 0};
        };
        const auto is_mem_write = [](u16 op) {
            return op == O(Op::A64WriteMemory8) || op == O(Op::A64WriteMemory16) || op == O(Op::A64WriteMemory32) ||
                   op == O(Op::A64WriteMemory64) || op == O(Op::A64WriteMemory128);
        };
        const auto is_mem_read = [](u16 op) {
            return op == O(Op::A64ReadMemory8) || op == O(Op::A64ReadMemory16) || op == O(Op::A64ReadMemory32) ||
                   op == O(Op::A64ReadMemory64) || op == O(Op::A64ReadMemory128);
        };

        // Pass A: Match 128-bit LDP pairs (ReadMemory64 + ReadMemory64 at [base+disp], [base+disp+8])
        for (u32 k1 = 0; k1 < n; ++k1) {
            if (skip_inst[k1] || fn.insts[base + k1].opcode != O(Op::A64ReadMemory64)) continue;
            const auto [b1, d1] = split_mem_addr(fn.insts[base + k1]);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;
            u32 u_set1 = ~0u;
            int g_lo = -1;
            for (u32 u : users[k1]) {
                const InstRec& ui = fn.insts[u];
                if (ui.opcode == O(Op::A64SetX) && !skip_set[u - base]) {
                    const int gg = GuestGprOf(ui);
                    if (gg >= 0 && gpr_xmm_pin[gg] >= 0 && gpr_xmm_lane[gg] == 0 && gpr_xmm_partner[gg] >= 0) {
                        u_set1 = u;
                        g_lo = gg;
                        break;
                    }
                }
            }
            if (g_lo < 0) continue;
            const int g_hi = gpr_xmm_partner[g_lo];
            const int hx = gpr_xmm_pin[g_lo];

            for (u32 k2 = k1 + 1; k2 < n; ++k2) {
                const u16 o2 = fn.insts[base + k2].opcode;
                if (is_mem_write(o2) || o2 == O(Op::A64CallSupervisor) || o2 == O(Op::A64ExceptionRaised) ||
                    o2 == O(Op::A64DataMemoryBarrier) || o2 == O(Op::A64DataSynchronizationBarrier)) break;
                if (skip_inst[k2] || o2 != O(Op::A64ReadMemory64)) continue;
                const auto [b2, d2] = split_mem_addr(fn.insts[base + k2]);
                if (b2 != b1 || d2 != d1 + 8) continue;
                u32 u_set2 = ~0u;
                for (u32 u : users[k2]) {
                    const InstRec& ui = fn.insts[u];
                    if (ui.opcode == O(Op::A64SetX) && !skip_set[u - base] && GuestGprOf(ui) == g_hi) {
                        u_set2 = u;
                        break;
                    }
                }
                if (u_set2 == ~0u) continue;
                // Verify neither g_lo nor g_hi has an earlier live alias clobbered at k1,
                // is read before its SetX, or is overwritten before max(last[k1], last[k2])
                bool ok = true;
                for (u32 j = 0; ok && j < k1; ++j) {
                    const InstRec& pj = fn.insts[base + j];
                    const int pgg = GuestGprOf(pj);
                    if (last[j] > static_cast<int>(k1) &&
                        ((pj.opcode == O(Op::A64GetX) && (pgg == g_lo || pgg == g_hi) && alias_ok[j]) ||
                         ldp_pair[j].hx == hx)) {
                        ok = false;
                    }
                    if (pj.opcode == O(Op::A64SetX) && (pgg == g_lo || pgg == g_hi) && realias_set[j] &&
                        pj.args[1].kind == 1 && pj.args[1].ref >= base && pj.args[1].ref < base + n &&
                        last[pj.args[1].ref - base] > static_cast<int>(k1)) {
                        ok = false;
                    }
                }
                for (u32 j = k1 + 1; ok && j < u_set1 - base; ++j) {
                    if (GuestGprOf(fn.insts[base + j]) == g_lo) ok = false;
                }
                for (u32 j = k1 + 1; j < u_set2 - base; ++j) {
                    if (GuestGprOf(fn.insts[base + j]) == g_hi) ok = false;
                }
                const int end_live = std::max(last[k1], last[k2]);
                for (int j = static_cast<int>(k1) + 1; ok && j <= end_live && j < static_cast<int>(n); ++j) {
                    const u32 gj = base + static_cast<u32>(j);
                    if (gj == u_set1 || gj == u_set2) continue;
                    const InstRec& wr = fn.insts[gj];
                    if (IsGuestWrite(wr) && (GuestGprOf(wr) == g_lo || GuestGprOf(wr) == g_hi)) {
                        ok = false;
                    }
                }
                if (ok) {
                    ldp_pair[k1] = LdpPair{static_cast<s8>(hx), static_cast<s32>(k2), static_cast<s32>(d1), b1};
                    skip_inst[k2] = true;
                    skip_set[u_set1 - base] = true;
                    skip_set[u_set2 - base] = true;
                    use(b1, static_cast<int>(k1));
                    break;
                }
            }
        }

        // Map any k2 loaded by LdpPair back to its hx
        std::vector<s8> ldp_k2_hx(n, -1);
        for (u32 k = 0; k < n; ++k) {
            if (ldp_pair[k].hx >= 0) {
                ldp_k2_hx[ldp_pair[k].k2] = ldp_pair[k].hx;
            }
        }

        // Pass B: Match 128-bit STP pairs (WriteMemory64 + WriteMemory64 at [base+disp], [base+disp+8])
        for (u32 k1 = 0; k1 < n; ++k1) {
            if (skip_inst[k1] || fn.insts[base + k1].opcode != O(Op::A64WriteMemory64) || stp_pair[k1].hx >= 0) continue;
            const InstRec& i1 = fn.insts[base + k1];
            if (i1.args[3].imm == 5 || i1.args[3].imm == 6) continue;
            if (!(i1.flags & InstWriteTrackSkip)) continue;  // must be grouped with k2 (or later)
            if (i1.args[2].kind != 1) continue;
            const u32 v1 = i1.args[2].ref;
            if (v1 < base || v1 >= base + n) continue;
            int hx = -1, g_lo = -1, g_hi = -1;
            bool from_ldp = false;
            if (ldp_pair[v1 - base].hx >= 0) {
                hx = ldp_pair[v1 - base].hx;
                from_ldp = true;
                for (const auto& xp : xmm_gpr_pins) {
                    if (xp.host_xmm == hx) {
                        g_lo = xp.g_lo;
                        g_hi = xp.g_hi;
                        break;
                    }
                }
            } else if (fn.insts[v1].opcode == O(Op::A64GetX) && alias_ok[v1 - base]) {
                const int gg = GuestGprOf(fn.insts[v1]);
                if (gg >= 0 && gpr_xmm_pin[gg] >= 0 && gpr_xmm_lane[gg] == 0 && gpr_xmm_partner[gg] >= 0) {
                    hx = gpr_xmm_pin[gg];
                    g_lo = gg;
                    g_hi = gpr_xmm_partner[gg];
                }
            }
            if (hx < 0) continue;
            const auto [b1, d1] = split_mem_addr(i1);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;

            for (u32 k2 = k1 + 1; k2 < n; ++k2) {
                const InstRec& i2 = fn.insts[base + k2];
                const u16 o2 = i2.opcode;
                if (is_mem_read(o2) || o2 == O(Op::A64CallSupervisor) || o2 == O(Op::A64ExceptionRaised) ||
                    o2 == O(Op::A64DataMemoryBarrier) || o2 == O(Op::A64DataSynchronizationBarrier)) break;
                if (IsGuestWrite(i2) && (GuestGprOf(i2) == g_lo || GuestGprOf(i2) == g_hi)) break;
                if (is_mem_write(o2)) {
                    if (!skip_inst[k2] && o2 == O(Op::A64WriteMemory64) && stp_pair[k2].hx < 0 &&
                        i2.args[3].imm != 5 && i2.args[3].imm != 6 &&
                        i2.args[2].kind == 1) {
                        const u32 v2 = i2.args[2].ref;
                        const auto [b2, d2] = split_mem_addr(i2);
                        bool match_v2 = false;
                        if (v2 >= base && v2 < base + n) {
                            if (from_ldp) {
                                match_v2 = (static_cast<s32>(v2 - base) == ldp_pair[v1 - base].k2);
                            } else {
                                match_v2 = (fn.insts[v2].opcode == O(Op::A64GetX) && alias_ok[v2 - base] &&
                                            GuestGprOf(fn.insts[v2]) == g_hi);
                            }
                        }
                        if (match_v2 && b2 == b1 && d2 == d1 + 8 && d2 >= INT32_MIN && d2 <= INT32_MAX &&
                            CanFoldMem(i2, static_cast<s32>(d2), 16, true)) {
                            skip_inst[k1] = true;
                            stp_pair[k2] = StpPair{static_cast<s8>(hx), static_cast<s32>(d1), b1};
                            use(b1, static_cast<int>(k2));
                        }
                    }
                    break;
                }
            }
        }
    }

    // 128-bit LDP / STP coalescing for adjacent unpinned guest GPR pairs (e.g. prologue/epilogue STP/LDP x20..x29)
    {
        const auto split_mem_addr = [&](const InstRec& mi) -> std::pair<u32, s64> {
            if (mi.args[1].kind != 1) return {~0u, 0};
            const u32 r = mi.args[1].ref;
            if (r >= base && r < base + n && addr_fold[r - base].base_ref != ~0u) {
                return {addr_fold[r - base].base_ref, addr_fold[r - base].disp};
            }
            if (r >= base && r < base + n) return {r, 0};
            return {~0u, 0};
        };
        const auto is_mem_write = [](u16 op) {
            return op == O(Op::A64WriteMemory8) || op == O(Op::A64WriteMemory16) || op == O(Op::A64WriteMemory32) ||
                   op == O(Op::A64WriteMemory64) || op == O(Op::A64WriteMemory128);
        };
        const auto is_mem_read = [](u16 op) {
            return op == O(Op::A64ReadMemory8) || op == O(Op::A64ReadMemory16) || op == O(Op::A64ReadMemory32) ||
                   op == O(Op::A64ReadMemory64) || op == O(Op::A64ReadMemory128);
        };
        const auto is_term_arg = [&](u32 gidx) {
            return b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 &&
                   fn.insts[b.term_value].args[0].ref == gidx;
        };

        // Pass C: Unpinned adjacent LDP (ReadMemory64 + ReadMemory64 -> SetX(g1), SetX(g2) with |g1-g2| == 1)
        for (u32 k1 = 0; k1 < n; ++k1) {
            if (skip_inst[k1] || fn.insts[base + k1].opcode != O(Op::A64ReadMemory64) || xmm_class[k1] ||
                ldp_pair[k1].hx >= 0 || mem64_to_xmm_gpr[k1] >= 0) continue;
            if (users[k1].size() != 1 || is_term_arg(base + k1)) continue;
            const u32 u_set1 = users[k1][0];
            if (u_set1 <= base + k1 || u_set1 >= base + n || skip_set[u_set1 - base]) continue;
            const InstRec& s1 = fn.insts[u_set1];
            if (s1.opcode != O(Op::A64SetX) || s1.args[1].kind != 1 || s1.args[1].ref != base + k1) continue;
            const int g1 = GuestGprOf(s1);
            if (g1 < 0 || g1 >= 31 || gpr_pin[g1] >= 0 || gpr_xmm_pin[g1] >= 0) continue;
            const auto [b1, d1] = split_mem_addr(fn.insts[base + k1]);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;

            for (u32 k2 = k1 + 1; k2 < n; ++k2) {
                const u16 o2 = fn.insts[base + k2].opcode;
                if (is_mem_write(o2) || o2 == O(Op::A64CallSupervisor) || o2 == O(Op::A64ExceptionRaised) ||
                    o2 == O(Op::A64DataMemoryBarrier) || o2 == O(Op::A64DataSynchronizationBarrier)) break;
                if (skip_inst[k2] || o2 != O(Op::A64ReadMemory64) || xmm_class[k2] ||
                    ldp_pair[k2].hx >= 0 || mem64_to_xmm_gpr[k2] >= 0) continue;
                const auto [b2, d2] = split_mem_addr(fn.insts[base + k2]);
                if (b2 != b1 || d2 != d1 + 8) continue;
                if (users[k2].size() != 1 || is_term_arg(base + k2)) continue;
                const u32 u_set2 = users[k2][0];
                if (u_set2 <= base + k2 || u_set2 >= base + n || skip_set[u_set2 - base]) continue;
                const InstRec& s2 = fn.insts[u_set2];
                if (s2.opcode != O(Op::A64SetX) || s2.args[1].kind != 1 || s2.args[1].ref != base + k2) continue;
                const int g2 = GuestGprOf(s2);
                if (g2 < 0 || g2 >= 31 || gpr_pin[g2] >= 0 || gpr_xmm_pin[g2] >= 0) continue;
                if (g2 != g1 + 1 && g1 != g2 + 1) continue;
                const u32 max_set = std::max(u_set1, u_set2) - base;
                bool ok = true;
                for (u32 j = k1 + 1; j <= max_set; ++j) {
                    const u32 gj = base + j;
                    if (gj == u_set1 || gj == u_set2) continue;
                    const int gg = GuestGprOf(fn.insts[gj]);
                    if (gg == g1 || gg == g2) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    ldp_mem_pair[k1] = MemGprPair{static_cast<s8>(std::min(g1, g2)), g1 > g2, static_cast<s32>(d1), b1, static_cast<s32>(k2)};
                    skip_inst[k2] = true;
                    skip_set[u_set1 - base] = true;
                    skip_set[u_set2 - base] = true;
                    use(b1, static_cast<int>(k1));
                    break;
                }
            }
        }

        // Pass D: Unpinned adjacent STP (GetX(g1), GetX(g2) -> WriteMemory64 + WriteMemory64 with |g1-g2| == 1)
        for (u32 k1 = 0; k1 < n; ++k1) {
            if (skip_inst[k1] || fn.insts[base + k1].opcode != O(Op::A64WriteMemory64) ||
                stp_pair[k1].hx >= 0 || stp_mem_pair[k1].g_lo >= 0) continue;
            const InstRec& i1 = fn.insts[base + k1];
            if (i1.args[3].imm == 5 || i1.args[3].imm == 6) continue;
            if (!(i1.flags & InstWriteTrackSkip)) continue;
            if (i1.args[2].kind != 1) continue;
            const u32 v1 = i1.args[2].ref;
            if (v1 < base || v1 >= base + k1 || skip_inst[v1 - base]) continue;
            if (fn.insts[v1].opcode != O(Op::A64GetX)) continue;
            const int g1 = GuestGprOf(fn.insts[v1]);
            if (g1 < 0 || g1 >= 31 || gpr_pin[g1] >= 0 || gpr_xmm_pin[g1] >= 0) continue;
            const auto [b1, d1] = split_mem_addr(i1);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;

            for (u32 k2 = k1 + 1; k2 < n; ++k2) {
                const InstRec& i2 = fn.insts[base + k2];
                const u16 o2 = i2.opcode;
                if (is_mem_read(o2) || o2 == O(Op::A64CallSupervisor) || o2 == O(Op::A64ExceptionRaised) ||
                    o2 == O(Op::A64DataMemoryBarrier) || o2 == O(Op::A64DataSynchronizationBarrier)) break;
                if (IsGuestWrite(i2) && GuestGprOf(i2) == g1) break;
                if (is_mem_write(o2)) {
                    if (!skip_inst[k2] && o2 == O(Op::A64WriteMemory64) && stp_pair[k2].hx < 0 &&
                        stp_mem_pair[k2].g_lo < 0 &&
                        i2.args[3].imm != 5 && i2.args[3].imm != 6 && i2.args[2].kind == 1) {
                        const u32 v2 = i2.args[2].ref;
                        const auto [b2, d2] = split_mem_addr(i2);
                        if (v2 >= base && v2 < base + k2 && !skip_inst[v2 - base] &&
                            fn.insts[v2].opcode == O(Op::A64GetX) && b2 == b1 && d2 == d1 + 8 &&
                            d2 >= INT32_MIN && d2 <= INT32_MAX && CanFoldMem(i2, static_cast<s32>(d2), 16, true)) {
                            const int g2 = GuestGprOf(fn.insts[v2]);
                            if (g2 >= 0 && g2 < 31 && gpr_pin[g2] < 0 && gpr_xmm_pin[g2] < 0 &&
                                (g2 == g1 + 1 || g1 == g2 + 1)) {
                                bool ok = true;
                                for (u32 j = v1 - base + 1; j <= k2 && ok; ++j) {
                                    if (IsGuestWrite(fn.insts[base + j]) && GuestGprOf(fn.insts[base + j]) == g1) ok = false;
                                }
                                for (u32 j = v2 - base + 1; j <= k2 && ok; ++j) {
                                    if (IsGuestWrite(fn.insts[base + j]) && GuestGprOf(fn.insts[base + j]) == g2) ok = false;
                                }
                                if (ok) {
                                    skip_inst[k1] = true;
                                    stp_mem_pair[k2] = MemGprPair{static_cast<s8>(std::min(g1, g2)), g1 > g2, static_cast<s32>(d1), b1, -1};
                                    use(b1, static_cast<int>(k2));
                                    if (users[v1 - base].size() == 1 && !is_term_arg(v1) && v1 != b1) {
                                        skip_inst[v1 - base] = true;
                                    }
                                    if (users[v2 - base].size() == 1 && !is_term_arg(v2) && v2 != b1) {
                                        skip_inst[v2 - base] = true;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
            }
        }
    }

    // Direct-to-pin targeting: unpinned Get/ReadMemory -> SetX/W/SP(pinned), ReadMemory32/64/128/FPVector -> SetS/D/Q(pinned)
    for (u32 k = 0; k + 1 < n; ++k) {
        if (skip_inst[k] || skip_set[k + 1]) continue;
        const InstRec& i = fn.insts[base + k];
        const InstRec& si = fn.insts[base + k + 1];
        const u16 o = i.opcode;
        const u16 so = si.opcode;
        if (!xmm_class[k] && (so == O(Op::A64SetX) || so == O(Op::A64SetW) || so == O(Op::A64SetSP))) {
            const int va = so == O(Op::A64SetSP) ? 0 : 1;
            const int sgg = GuestGprOf(si);
            if (sgg >= 0 && gpr_pin[sgg] >= 0 && si.args[va].kind == 1 && si.args[va].ref == base + k) {
                const bool is_unpinned_get = (o == O(Op::A64GetX) || o == O(Op::A64GetW) || o == O(Op::A64GetSP)) &&
                                             GuestGprOf(i) >= 0 && gpr_pin[GuestGprOf(i)] < 0 && gpr_xmm_pin[GuestGprOf(i)] < 0;
                const bool is_read = (o == O(Op::A64ReadMemory8) || o == O(Op::A64ReadMemory16) ||
                                      o == O(Op::A64ReadMemory32) || o == O(Op::A64ReadMemory64)) &&
                                     ldp_pair[k].hx < 0 && ldp_mem_pair[k].g_lo < 0 && mem64_to_xmm_gpr[k] < 0;
                const bool width_ok = (so != O(Op::A64SetW)) ||
                                      (o == O(Op::A64GetW) || o == O(Op::A64ReadMemory8) ||
                                       o == O(Op::A64ReadMemory16) || o == O(Op::A64ReadMemory32));
                if ((is_unpinned_get || is_read) && width_ok) {
                    bool ok = true;
                    for (int j = static_cast<int>(k) + 2; j <= last[k] && j < static_cast<int>(n); ++j) {
                        const InstRec& wr = fn.insts[base + j];
                        if (IsGuestWrite(wr) && GuestGprOf(wr) == sgg) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        direct_pin_gpr[k] = static_cast<s8>(sgg);
                        skip_set[k + 1] = true;
                    }
                }
            }
        } else if ((so == O(Op::A64SetQ) || so == O(Op::A64SetD) || so == O(Op::A64SetS)) &&
                   si.args[1].kind == 1 && si.args[1].ref == base + k) {
            const int sq = static_cast<int>(si.args[0].imm);
            if (sq >= 0 && sq < 32 && q_pin[sq] >= 0) {
                const bool is_vec_fp = so == O(Op::A64SetQ) && opts.fast_nan &&
                                       (o == O(Op::FPVectorAdd32) || o == O(Op::FPVectorAdd64) ||
                                        o == O(Op::FPVectorSub32) || o == O(Op::FPVectorSub64) ||
                                        o == O(Op::FPVectorMul32) || o == O(Op::FPVectorMul64));
                const bool is_mem_q = (so == O(Op::A64SetQ) && o == O(Op::A64ReadMemory128)) ||
                                      (so == O(Op::A64SetD) && o == O(Op::A64ReadMemory64) && xmm_class[k]) ||
                                      (so == O(Op::A64SetS) && o == O(Op::A64ReadMemory32) && xmm_class[k]);
                if (is_mem_q || is_vec_fp) {
                    bool ok = true;
                    for (int j = static_cast<int>(k) + 2; j <= last[k] && j < static_cast<int>(n); ++j) {
                        const InstRec& wr = fn.insts[base + j];
                        if (IsGuestWrite(wr) && GuestQOf(wr) == sq) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        direct_pin_q[k] = static_cast<s8>(sq);
                        skip_set[k + 1] = true;
                    }
                }
            }
        } else if (k + 2 < n && !skip_set[k + 2] && xmm_class[k] &&
                   (o == O(Op::A64ReadMemory64) || o == O(Op::A64ReadMemory32)) &&
                   skip_xmm_zext[k + 1] && si.args[0].kind == 1 && si.args[0].ref == base + k &&
                   users[k].size() == 1 && users[k + 1].size() == 1) {
            const InstRec& si2 = fn.insts[base + k + 2];
            if (si2.opcode == O(Op::A64SetQ) && si2.args[1].kind == 1 && si2.args[1].ref == base + k + 1) {
                const int sq = static_cast<int>(si2.args[0].imm);
                if (sq >= 0 && sq < 32 && q_pin[sq] >= 0) {
                    direct_pin_q[k] = static_cast<s8>(sq);
                    skip_inst[k + 1] = true;
                    skip_set[k + 2] = true;
                }
            }
        }
    }
}

bool OwnCompiler::LowerInst(u32 g) {
    const InstRec& i = I(g);
    const u16 o = i.opcode;
    const bool w = (i.type & kU64) != 0;
    mw |= WrittenBit(i);
    locked_gpr = locked_xmm = 0;
    const auto r32 = [](const Reg64& r) { return r.cvt32(); };

    if (skip_inst[Pos(g)]) {
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1) {
                const u32 v = Ref(i, a);
                if (v >= base && v - base < loc.size() && last[v - base] <= Pos(g) && L(v).defined) {
                    FreeValue(v);
                }
            }
        }
        return true;
    }

    switch (static_cast<Op>(o)) {
    case Op::Void: case Op::Identity: case Op::A64SetPC: case Op::A64SetCheckBit: case Op::PushRSB:
        break;
    case Op::GetNZCVFromOp: case Op::GetCarryFromOp: case Op::GetOverflowFromOp:
        break;  // computed at the op
    // ---- guest state
    case Op::A64GetX: case Op::A64GetW: case Op::A64GetSP: {
        const int gg = GuestGprOf(i);
        if (gpr_pin[gg] >= 0) {
            if (alias_ok[Pos(g)]) {
                Alias(g, gpr_pin[gg], false);
            } else {
                const Reg64 d = DefGpr(g);
                c.mov(d, R(gpr_pin[gg]));
            }
        } else if (gpr_xmm_pin[gg] >= 0) {
            const Xmm px = X(gpr_xmm_pin[gg]);
            const u8 lane = static_cast<u8>(gpr_xmm_lane[gg]);
            if (o == O(Op::A64GetX)) {
                if (alias_ok[Pos(g)]) {
                    Alias(g, gpr_xmm_pin[gg], true, lane);
                } else if (lane == 0 && xmm_class[Pos(g)]) {
                    const Xmm d = DefXmm(g);
                    c.vmovq(d, px);
                } else {
                    const Reg64 d = DefGpr(g);
                    lane == 1 ? c.vpextrq(d, px, 1) : c.vmovq(d, px);
                }
            } else {
                const Reg64 d = DefGpr(g);
                lane == 1 ? c.vpextrd(d.cvt32(), px, 2) : c.vmovd(d.cvt32(), px);
            }
        } else if (direct_pin_gpr[Pos(g)] >= 0) {
            const Reg64 d = R(gpr_pin[direct_pin_gpr[Pos(g)]]);
            if (o == O(Op::A64GetW)) {
                c.mov(d.cvt32(), dword[r15 + GprOffset(gg)]);
            } else {
                c.mov(d, qword[r15 + GprOffset(gg)]);
            }
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[direct_pin_gpr[Pos(g)]], false);
            }
        } else {
            const Reg64 d = DefGpr(g);
            if (o == O(Op::A64GetW)) {
                c.mov(d.cvt32(), dword[r15 + GprOffset(gg)]);
            } else {
                c.mov(d, qword[r15 + GprOffset(gg)]);
            }
        }
        break;
    }
    case Op::A64SetX: case Op::A64SetW: case Op::A64SetSP: {
        if (skip_set[Pos(g)]) {
            break;
        }
        const int gg = GuestGprOf(i);
        if (sunk_add_at_set[Pos(g)] >= 0) {
            const InstRec& ai = I(static_cast<u32>(sunk_add_at_set[Pos(g)]));
            const bool is_sub = ai.opcode == O(Op::Sub32) || ai.opcode == O(Op::Sub64);
            const bool is_w = (ai.type & kU64) != 0;
            const Reg64 p = R(gpr_pin[gg]);
            const Reg p_ = is_w ? static_cast<const Reg&>(p) : static_cast<const Reg&>(p.cvt32());
            const u32 im = static_cast<u32>(Imm(ai, 1));
            is_sub ? c.sub(p_, im) : c.add(p_, im);
            break;
        }
        const int va = o == O(Op::A64SetSP) ? 0 : 1;
        const bool word = o == O(Op::A64SetW);
        if (gpr_pin[gg] >= 0) {
            const Reg64 p = R(gpr_pin[gg]);
            if (IsImm(i, va)) {
                if (word) {
                    c.mov(p.cvt32(), static_cast<u32>(Imm(i, va)));
                } else if (page_base_val != 0 && Imm(i, va) == page_base_val) {
                    c.mov(p, GetPageBaseReg());
                } else {
                    c.mov(p, Imm(i, va));
                }
            } else {
                const Reg64 v = ValGpr(Ref(i, va));
                if (word) {
                    c.mov(p.cvt32(), v.cvt32());
                } else if (v.getIdx() != p.getIdx()) {
                    c.mov(p, v);
                }
                if (realias_set[Pos(g)] && !L(Ref(i, va)).alias) {
                    const u32 vref = Ref(i, va);
                    FreeValue(vref);
                    Alias(vref, gpr_pin[gg], false);
                }
            }
        } else if (gpr_xmm_pin[gg] >= 0) {
            const Xmm px = X(gpr_xmm_pin[gg]);
            const u8 lane = static_cast<u8>(gpr_xmm_lane[gg]);
            const bool paired = gpr_xmm_partner[gg] >= 0;
            if (word) {
                if (IsImm(i, va)) {
                    const Reg64 t = ScratchGpr();
                    c.mov(t.cvt32(), static_cast<u32>(Imm(i, va)));
                    paired ? c.vpinsrq(px, px, t, lane) : c.vmovd(px, t.cvt32());
                } else {
                    const Reg64 v = ValGpr(Ref(i, va));
                    if (paired) {
                        const Reg64 t = ScratchGpr();
                        c.mov(t.cvt32(), v.cvt32());
                        c.vpinsrq(px, px, t, lane);
                    } else {
                        c.vmovd(px, v.cvt32());
                    }
                    if (realias_set[Pos(g)] && !L(Ref(i, va)).alias) {
                        const u32 vref = Ref(i, va);
                        FreeValue(vref);
                        Alias(vref, gpr_xmm_pin[gg], true, lane);
                    }
                }
            } else if (!paired && i.args[va].kind == 1 && L(Ref(i, va)).xmm >= 0 && L(Ref(i, va)).xmm_lane == 0) {
                const Xmm v = ValXmm(Ref(i, va));
                if (v.getIdx() != px.getIdx()) {
                    c.vmovq(px, v);
                }
                if (realias_set[Pos(g)] && !L(Ref(i, va)).alias) {
                    const u32 vref = Ref(i, va);
                    FreeValue(vref);
                    Alias(vref, gpr_xmm_pin[gg], true, lane);
                }
            } else {
                const Reg64 v = ArgGpr(i, va);
                paired ? c.vpinsrq(px, px, v, lane) : c.vmovq(px, v);
                if (realias_set[Pos(g)] && i.args[va].kind == 1 && !L(Ref(i, va)).alias) {
                    const u32 vref = Ref(i, va);
                    FreeValue(vref);
                    Alias(vref, gpr_xmm_pin[gg], true, lane);
                }
            }
        } else {
            const Address m = qword[r15 + GprOffset(gg)];
            if (word) {
                if (IsImm(i, va)) {
                    const u32 im = static_cast<u32>(Imm(i, va));
                    if (im <= 0x7FFFFFFFu) {
                        c.mov(m, im);
                    } else {
                        const Reg64 t = ScratchGpr();
                        c.mov(t.cvt32(), im);
                        c.mov(m, t);
                    }
                } else {
                    const u32 vref = Ref(i, va);
                    const Reg64 v = ValGpr(vref);
                    if (vref >= base && vref < base + zext_bits.size() && zext_bits[vref - base] <= 32) {
                        c.mov(m, v);
                    } else {
                        const Reg64 t = ScratchGpr();
                        c.mov(t.cvt32(), v.cvt32());
                        c.mov(m, t);
                    }
                }
            } else if (IsImm(i, va) && page_base_val != 0 && Imm(i, va) == page_base_val) {
                c.mov(m, GetPageBaseReg());
            } else if (FitsImm32(i, va)) {
                c.mov(m, Imm(i, va));  // sign extended
            } else {
                const Reg64 v = ArgGpr(i, va);
                c.mov(m, v);
            }
        }
        break;
    }
    case Op::A64GetQ: case Op::A64GetD: case Op::A64GetS: {
        const int q = static_cast<int>(Imm(i, 0));
        if (q_pin[q] >= 0) {
            const Xmm p = X(q_pin[q]);
            if (alias_ok[Pos(g)]) {
                Alias(g, q_pin[q], true);
                break;
            }
            const Xmm d = DefXmm(g);
            if (o == O(Op::A64GetQ)) {
                c.vmovaps(d, p);
            } else if (o == O(Op::A64GetD)) {
                c.vmovq(d, p);
            } else {
                c.vinsertps(d, p, p, 0x0E);
            }
        } else {
            const Xmm d = DefXmm(g);
            const int off = kStV + 16 * q;
            if (o == O(Op::A64GetQ)) {
                c.vmovups(d, ptr[r15 + off]);
            } else if (o == O(Op::A64GetD)) {
                c.vmovq(d, qword[r15 + off]);
            } else {
                c.vmovd(d, dword[r15 + off]);
            }
        }
        break;
    }
    case Op::A64SetQ: case Op::A64SetD: case Op::A64SetS: {
        if (skip_set[Pos(g)]) {
            break;
        }
        const int q = static_cast<int>(Imm(i, 0));
        if (q_pin[q] >= 0 && i.args[1].kind == 1 && IsZeroVec(Ref(i, 1))) {
            const Xmm p = X(q_pin[q]);
            c.vxorps(p, p, p);
            break;
        }
        const Xmm v = ArgXmm(i, 1);
        const int bits = i.args[1].kind == 1 ? xmm_zext_bits[Ref(i, 1) - base] : 128;
        const bool full = o == O(Op::A64SetQ) || bits <= (o == O(Op::A64SetD) ? 64 : 32);
        if (q_pin[q] >= 0) {
            const Xmm p = X(q_pin[q]);
            if (full) {
                if (v.getIdx() != p.getIdx()) {
                    c.vmovaps(p, v);
                }
                if (realias_set[Pos(g)] && i.args[1].kind == 1 && !L(Ref(i, 1)).alias) {
                    const u32 vref = Ref(i, 1);
                    FreeValue(vref);
                    Alias(vref, q_pin[q], true);
                }
            } else if (o == O(Op::A64SetD)) {
                c.vmovq(p, v);
            } else {
                c.vinsertps(p, v, v, 0x0E);
            }
        } else {
            const int off = kStV + 16 * q;
            if (full) {
                c.vmovups(ptr[r15 + off], v);
            } else if (o == O(Op::A64SetD)) {
                const Xmm t = ScratchXmm();
                c.vmovq(t, v);
                c.vmovups(ptr[r15 + off], t);
            } else {
                const Xmm t = ScratchXmm();
                c.vinsertps(t, v, v, 0x0E);
                c.vmovups(ptr[r15 + off], t);
            }
        }
        break;
    }
    case Op::A64SetNZCV: {
        if (live_after[Pos(g)]) {
            const Reg64 v = ArgGpr(i, 0);
            c.mov(dword[r15 + kStNZCV], v.cvt32());
        }
        break;
    }
    case Op::A64SetNZCVRaw: {
        if (live_after[Pos(g)]) {
            const Reg64 v = ArgGpr(i, 0);
            c.mov(dword[r15 + kStNZCV], v.cvt32());
        }
        break;
    }
    case Op::A64GetNZCVRaw: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), dword[r15 + kStNZCV]);
        break;
    }
    case Op::A64GetCFlag: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), dword[r15 + kStNZCV]);
        c.shr(d.cvt32(), 29);
        c.and_(d.cvt32(), 1);
        break;
    }
    case Op::A64GetFPCR: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), dword[r15 + offsetof(AotGuestState, fpcr)]);
        break;
    }
    case Op::A64GetCTR: {
        // Same virtual cache geometry as ArmDynarmic64 and the reference JIT.
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), 0x8444c004u);
        break;
    }
    case Op::A64GetTPIDRRO: {
        const Reg64 d = DefGpr(g);
        c.mov(d, qword[r15 + kStTpidrro]);
        break;
    }
    case Op::A64GetTPIDR: {
        const Reg64 d = DefGpr(g);
        c.mov(d, qword[r15 + kStTpidr]);
        break;
    }
    case Op::A64SetTPIDR: {
        const Reg64 v = ArgGpr(i, 0);
        c.mov(qword[r15 + kStTpidr], v);
        break;
    }
    case Op::A64DataMemoryBarrier: case Op::A64DataSynchronizationBarrier:
        c.mfence();
        break;
    case Op::A64InstructionSynchronizationBarrier:
        break;
    case Op::A64ClearExclusive:
        c.mov(qword[r15 + kStExclAddr], -1);
        break;
    case Op::A64GetCNTPCT: {
        // Call the emulator's 19.2 MHz wall-clock callback (fast_svc(st, 0x1E)) when present so
        // CNTPCT_EL0 matches Dynarmic::GetCNTPCT() and svcGetSystemTick; fall back to rdtsc otherwise.
        EvictGpr(0);
        gpr_owner[0] = kScratchOwner;
        locked_gpr |= 1u << 0;
        const SaveSet s = LiveVolatile();
        if (max_slots == 0) max_slots = 1;  // ensure framed alignment matching kColdSubFramed
        const int cs = ColdSub();
        Label use_rdtsc, done_cnt;
        c.cmp(qword[r15 + kStFastSvc], 0);
        c.je(use_rdtsc, CodeGenerator::T_AUTO);
        c.sub(rsp, cs);
        Save(s);
        c.mov(rcx, r15);
        c.mov(edx, 0x1Eu);
        c.call(qword[r15 + kStFastSvc]);
        Restore(s);
        c.add(rsp, cs);
        c.jmp(done_cnt, CodeGenerator::T_AUTO);
        c.L(use_rdtsc);
        c.push(rdx);
        c.rdtsc();
        c.shl(rdx, 32);
        c.or_(rax, rdx);
        c.pop(rdx);
        c.L(done_cnt);
        const Reg64 d = DefGpr(g);
        if (d.getIdx() != 0) c.mov(d, rax);
        break;
    }
    case Op::A64ExclusiveReadMemory8: case Op::A64ExclusiveReadMemory16:
    case Op::A64ExclusiveReadMemory32: case Op::A64ExclusiveReadMemory64: {
        const Reg64 va = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g);
        const u32 trap_off = static_cast<u32>(c.getSize());
        switch (static_cast<Op>(o)) {
        case Op::A64ExclusiveReadMemory8: c.movzx(d.cvt32(), Mem(va, 8, 0)); break;
        case Op::A64ExclusiveReadMemory16: c.movzx(d.cvt32(), Mem(va, 16, 0)); break;
        case Op::A64ExclusiveReadMemory32: c.mov(d.cvt32(), Mem(va, 32, 0)); break;
        default: c.mov(d, Mem(va, 64, 0)); break;
        }
        EmitFastmemLoadFallback(trap_off, va, 0, o == O(Op::A64ExclusiveReadMemory8) ? 1
                                               : o == O(Op::A64ExclusiveReadMemory16) ? 2
                                               : o == O(Op::A64ExclusiveReadMemory32) ? 4 : 8,
                                false, d.getIdx());
        c.mov(qword[r15 + kStExclAddr], va);
        c.mov(qword[r15 + kStExclValue], d);
        break;
    }
    case Op::A64ExclusiveWriteMemory8: case Op::A64ExclusiveWriteMemory16:
    case Op::A64ExclusiveWriteMemory32: case Op::A64ExclusiveWriteMemory64: {
        EvictGpr(0);
        gpr_owner[0] = kScratchOwner;
        locked_gpr |= 1u << 0;
        const Reg64 va = ArgGpr(i, 1);
        const Reg64 val = ArgGpr(i, 2);
        c.mov(rax, qword[r15 + kStExclAddr]);
        c.mov(qword[r15 + kStExclAddr], -1);
        c.cmp(rax, va);
        Label fail_excl, done_excl;
        c.jne(fail_excl, CodeGenerator::T_AUTO);
        c.mov(rax, qword[r15 + kStExclValue]);
        const u32 xtrap_off = static_cast<u32>(c.getSize());  // the lock prefix starts the instruction
        c.lock();
        switch (static_cast<Op>(o)) {
        case Op::A64ExclusiveWriteMemory8: c.cmpxchg(Mem(va, 8, 0), val.cvt8()); break;
        case Op::A64ExclusiveWriteMemory16: c.cmpxchg(Mem(va, 16, 0), val.cvt16()); break;
        case Op::A64ExclusiveWriteMemory32: c.cmpxchg(Mem(va, 32, 0), val.cvt32()); break;
        default: c.cmpxchg(Mem(va, 64, 0), val); break;
        }
        EmitFastmemExclusiveFallback(xtrap_off, va, o == O(Op::A64ExclusiveWriteMemory8) ? 1
                                                 : o == O(Op::A64ExclusiveWriteMemory16) ? 2
                                                 : o == O(Op::A64ExclusiveWriteMemory32) ? 4 : 8,
                                     val.getIdx());
        c.setne(al);
        c.movzx(eax, al);
        c.jmp(done_excl, CodeGenerator::T_AUTO);
        c.L(fail_excl);
        c.mov(eax, 1);
        c.L(done_excl);
        // Release val scratch before allocating d & running StoreTracked (keeps peak locked GPRs <= 3)
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != 0 && r != va.getIdx()) {
                gpr_owner[r] = kFree;
            }
        }
        locked_gpr = (1u << 0) | ((gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u);
        const Reg64 d = DefGpr(g);
        if (d.getIdx() != 0) c.mov(d.cvt32(), eax);
        gpr_owner[0] = (d.getIdx() == 0) ? static_cast<int>(g) : kFree;
        locked_gpr = ((gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u) | (1u << d.getIdx());
        const int bytes = o == O(Op::A64ExclusiveWriteMemory8) ? 1
                        : o == O(Op::A64ExclusiveWriteMemory16) ? 2
                        : o == O(Op::A64ExclusiveWriteMemory32) ? 4 : 8;
        StoreTracked(i, va, bytes, 0, d.getIdx());
        break;
    }
    case Op::A64CallSupervisor: case Op::A64ExceptionRaised: {
        const u64 pc = o == O(Op::A64CallSupervisor) ? blk->end_pc : Imm(i, 0);
        const u32 svc_num = o == O(Op::A64CallSupervisor) ? static_cast<u32>(Imm(i, 0)) : 0u;
        if (o == O(Op::A64CallSupervisor) && !host_entry &&
            blk->kind == static_cast<u32>(BlockKind::Jump) &&
            (svc_num == 0x10u || svc_num == 0x1Eu)) {
            Label slow_svc;
            c.cmp(qword[r15 + kStFastSvc], 0);
            c.je(slow_svc, CodeGenerator::T_NEAR);
            c.cmp(dword[r15 + kStHalt], 0);
            c.jne(slow_svc, CodeGenerator::T_NEAR);
            if (svc_num == 0x10u) {
                // GetCurrentProcessorNumber: pure read of core_index -> X0.
                if (gpr_pin[0] >= 0) {
                    c.mov(R(gpr_pin[0]).cvt32(), dword[r15 + kStCoreIndex]);
                } else {
                    c.mov(eax, dword[r15 + kStCoreIndex]);
                    c.mov(qword[r15 + kStX], rax);
                }
            } else {
                // GetSystemTick: direct C++ callback without unwinding the AOT trampoline.
                const SaveSet s = LiveVolatile();
                if (max_slots == 0) max_slots = 1;  // ensure framed alignment matching kColdSubFramed
                const int cs = ColdSub();
                c.sub(rsp, cs);
                Save(s);
                c.mov(rcx, r15);
                c.mov(edx, svc_num);
                c.call(qword[r15 + kStFastSvc]);
                if (gpr_pin[0] >= 0) {
                    c.mov(R(gpr_pin[0]), rax);
                } else {
                    c.mov(qword[r15 + kStX], rax);
                }
                Restore(s);
                c.add(rsp, cs);
            }
            const size_t bi_snap = cur_bi;
            deferred.push_back([this, slow_svc, svc_num, pc, bi_snap]() mutable {
                c.L(slow_svc);
                c.mov(dword[r15 + 876], svc_num);
                c.mov(rax, pc);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitSvc);
                c.xor_(eax, eax);
                if (per_exit_flush) {
                    FlushLocalPins(CallLiveness() ? may_def_out[bi_snap] : must_def_out[bi_snap]);
                    c.jmp(epi_raw, CodeGenerator::T_NEAR);
                } else {
                    c.jmp(epi, CodeGenerator::T_NEAR);
                }
            });
            break;
        }
        if (o == O(Op::A64CallSupervisor)) c.mov(dword[r15 + 876], svc_num);
        c.mov(rax, pc);
        c.mov(qword[r15 + kStPC], rax);
        SetExit(o == O(Op::A64CallSupervisor) ? AotExitSvc : AotExitUnsupported);
        c.xor_(eax, eax);
        if (per_exit_flush) {
            FlushLocalPins(CallLiveness() ? may_def_out[cur_bi] : must_def_out[cur_bi]);
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        return false;
    }
    // ---- flags
    case Op::NZCVFromPackedFlags: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), static_cast<u32>(Imm(i, 0)));
        break;
    }
    case Op::GetCFlagFromNZCV: {
        const Reg64 d = DefGpr(g, 0);
        c.shr(d.cvt32(), 29);
        c.and_(d.cvt32(), 1);
        break;
    }
    case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV: {
        if (o == O(Op::ConditionalSelectNZCV) && !needed[Pos(g)]) {
            break;
        }
        const u32 cond = static_cast<u32>(Imm(i, 0));
        // Compute host flags first before loading x and y (keeps peak locked GPRs <= 3).
        // mov / spill / reload in ArgGpr & AllocGpr do not modify x86 flags.
        const CC cc = CondFor(g, cond, fused[Pos(g)] != 0);
        FreeScratch();
        locked_gpr = 0;
        if ((o == O(Op::ConditionalSelect32) || o == O(Op::ConditionalSelect64)) && xmm_class[Pos(g)]) {
            if (cc == kAlways) {
                DefXmm(g, 1);
                break;
            }
            if (cc == kNever) {
                DefXmm(g, 2);
                break;
            }
            const Reg64 tm = ScratchGpr();
            Setcc(cc, tm.cvt8());
            c.movzx(tm.cvt32(), tm.cvt8());
            c.neg(tm);
            const Xmm mask = ScratchXmm();
            c.vmovq(mask, tm);
            gpr_owner[tm.getIdx()] = kFree;
            locked_gpr &= ~(1u << tm.getIdx());
            const Xmm x = ArgXmm(i, 1);
            const Xmm y = ArgXmm(i, 2);
            const Xmm d = DefXmm(g);
            if (o == O(Op::ConditionalSelect64)) {
                c.vblendvpd(d, y, x, mask);
            } else {
                c.vblendvps(d, y, x, mask);
            }
            break;
        }
        const Reg64 x = ArgGpr(i, 1);
        const Reg64 y = ArgGpr(i, 2);
        const Reg64 d = R(AllocGpr(static_cast<int>(g)));
        L(g).gpr = static_cast<s8>(d.getIdx());
        L(g).defined = true;
        if (d.getIdx() != y.getIdx()) {
            c.mov(d, y);
        }
        Cmov(cc, d, x);
        break;
    }
    // ---- integer
    case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64: {
        const bool sub = o == O(Op::Sub32) || o == O(Op::Sub64);
        const bool flags = !pseudo_of[Pos(g)].empty();
        if (addr_folded_only[Pos(g)] || (last[Pos(g)] == Pos(g) && !flags)) {
            break;  // folded into memory operands or only read by a re-emitted compare
        }
        const bool carry_imm = IsImm(i, 2);
        const u64 cin = carry_imm ? Imm(i, 2) : 0;
        const bool neutral_carry = carry_imm && ((sub && cin == 1) || (!sub && cin == 0));
        // Direct in-place update on a pinned guest GPR (eliminates `lea tmp, [pin+imm]; mov pin, tmp`)
        if (inplace_pin[Pos(g)] >= 0) {
            const Reg64 p = R(gpr_pin[inplace_pin[Pos(g)]]);
            const Reg p_ = w ? static_cast<const Reg&>(p) : static_cast<const Reg&>(p.cvt32());
            if (FitsImm32(i, 1, w)) {
                const u32 im = static_cast<u32>(Imm(i, 1));
                sub ? c.sub(p_, im) : c.add(p_, im);
            } else {
                const Reg64 b = ArgGpr(i, 1);
                const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                sub ? c.sub(p_, b_) : c.add(p_, b_);
            }
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[inplace_pin[Pos(g)]], false);
            }
            break;
        }
        // Direct LEA into a pinned guest GPR destination (e.g. `lea r10, [rbp + rsi]`)
        if (lea_pin[Pos(g)] >= 0) {
            const Reg64 p = R(gpr_pin[lea_pin[Pos(g)]]);
            const Reg64 a = ValGpr(Ref(i, 0));
            if (FitsImm32(i, 1, w)) {
                const s32 disp = sub ? -static_cast<s32>(static_cast<u32>(Imm(i, 1)))
                                     : static_cast<s32>(static_cast<u32>(Imm(i, 1)));
                if (w) {
                    c.lea(p, ptr[a + disp]);
                } else {
                    c.lea(p.cvt32(), ptr[a + disp]);
                }
            } else {
                const Reg64 b = ValGpr(Ref(i, 1));
                if (w) {
                    c.lea(p, ptr[a + b]);
                } else {
                    c.lea(p.cvt32(), ptr[a + b]);
                }
            }
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[lea_pin[Pos(g)]], false);
            }
            break;
        }
        // CMP (Sub with dead result, neutral carry, only flags needed): emit `cmp` directly without copying arg 0
        if (sub && neutral_carry && last[Pos(g)] == Pos(g) && flags) {
            if (cmp_mem_arg0[Pos(g)] >= 0) {
                const int gg = cmp_mem_arg0[Pos(g)];
                const u32 im = static_cast<u32>(Imm(i, 1));
                w ? c.cmp(qword[r15 + GprOffset(gg)], im) : c.cmp(dword[r15 + GprOffset(gg)], im);
            } else {
                const Reg64 a = ArgGpr(i, 0);
                const Reg a_ = w ? static_cast<const Reg&>(a) : static_cast<const Reg&>(a.cvt32());
                if (FitsImm32(i, 1, w)) {
                    c.cmp(a_, static_cast<u32>(Imm(i, 1)));
                } else if (cmp_mem_arg1[Pos(g)] >= 0) {
                    const int gg = cmp_mem_arg1[Pos(g)];
                    w ? c.cmp(a, qword[r15 + GprOffset(gg)]) : c.cmp(a.cvt32(), dword[r15 + GprOffset(gg)]);
                } else {
                    const Reg64 b = ArgGpr(i, 1);
                    const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                    c.cmp(a_, b_);
                }
            }
            FreeScratch();
            locked_gpr = 0;
            CapturePseudo(g, true, false);
            break;
        }
        // 3-operand LEA avoids a `mov d, a` copy when operand 0 is an alias or stays live
        if (!flags && neutral_carry && i.args[0].kind == 1) {
            const u32 a0 = Ref(i, 0);
            const Loc& l0 = L(a0);
            const bool can_reuse0 = l0.gpr >= 0 && !l0.alias && last[a0 - base] == Pos(g) && gpr_owner[l0.gpr] == static_cast<int>(a0);
            if (!can_reuse0) {
                if (FitsImm32(i, 1, w)) {
                    const s64 raw = static_cast<s64>(Imm(i, 1));
                    const s64 disp = sub ? -raw : raw;
                    if (!w || (disp >= INT32_MIN && disp <= INT32_MAX && !(sub && raw == INT64_MIN))) {
                        const Reg64 a = ValGpr(a0);
                        const Reg64 d = DefGpr(g);
                        const s32 d32 = sub ? -static_cast<s32>(static_cast<u32>(Imm(i, 1)))
                                            : static_cast<s32>(static_cast<u32>(Imm(i, 1)));
                        if (w) {
                            c.lea(d, ptr[a + d32]);
                        } else {
                            c.lea(d.cvt32(), ptr[a + d32]);
                        }
                        break;
                    }
                } else if (!sub && i.args[1].kind == 1) {
                    const Reg64 a = ValGpr(a0);
                    const Reg64 b = ValGpr(Ref(i, 1));
                    const Reg64 d = DefGpr(g);
                    if (w) {
                        c.lea(d, ptr[a + b]);
                    } else {
                        c.lea(d.cvt32(), ptr[a + b]);
                    }
                    break;
                }
            }
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        const auto emit_op = [&](bool with_carry) {
            if (FitsImm32(i, 1, w)) {
                const u32 im = static_cast<u32>(Imm(i, 1));
                if (sub) {
                    with_carry ? c.sbb(d_, im) : c.sub(d_, im);
                } else {
                    with_carry ? c.adc(d_, im) : c.add(d_, im);
                }
            } else {
                const Reg64 b = ArgGpr(i, 1);
                const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                if (sub) {
                    with_carry ? c.sbb(d_, b_) : c.sub(d_, b_);
                } else {
                    with_carry ? c.adc(d_, b_) : c.add(d_, b_);
                }
            }
        };
        if (!carry_imm) {
            const Reg64 cr = ArgGpr(i, 2);
            c.bt(cr.cvt32(), 0);
            if (sub) {
                c.cmc();
            }
            emit_op(true);
        } else if (neutral_carry) {
            emit_op(false);
        } else {
            c.stc();
            emit_op(true);
        }
        FreeScratch();
        locked_gpr = 0;
        CapturePseudo(g, sub);
        break;
    }
    case Op::And32: case Op::And64: case Op::Or32: case Op::Or64: case Op::Eor32: case Op::Eor64: {
        const bool flags = !pseudo_of[Pos(g)].empty();
        if (last[Pos(g)] == Pos(g) && !flags) {
            break;
        }
        // TST (And with dead result, only flags needed): emit `test` directly without copying arg 0
        if ((o == O(Op::And32) || o == O(Op::And64)) && last[Pos(g)] == Pos(g) && flags) {
            const Reg64 a = ArgGpr(i, 0);
            const Reg a_ = w ? static_cast<const Reg&>(a) : static_cast<const Reg&>(a.cvt32());
            if (FitsImm32(i, 1, w)) {
                c.test(a_, static_cast<u32>(Imm(i, 1)));
            } else {
                const Reg64 b = ArgGpr(i, 1);
                const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                c.test(a_, b_);
            }
            FreeScratch();
            locked_gpr = 0;
            CapturePseudo(g, false, true);
            break;
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        if (FitsImm32(i, 1, w)) {
            const u32 im = static_cast<u32>(Imm(i, 1));
            if (o == O(Op::And32) || o == O(Op::And64)) {
                c.and_(d_, im);
            } else if (o == O(Op::Or32) || o == O(Op::Or64)) {
                c.or_(d_, im);
            } else {
                c.xor_(d_, im);
            }
        } else {
            const Reg64 b = ArgGpr(i, 1);
            const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
            if (o == O(Op::And32) || o == O(Op::And64)) {
                c.and_(d_, b_);
            } else if (o == O(Op::Or32) || o == O(Op::Or64)) {
                c.or_(d_, b_);
            } else {
                c.xor_(d_, b_);
            }
        }
        FreeScratch();
        locked_gpr = 0;
        CapturePseudo(g, false, true);
        break;
    }
    case Op::AndNot32: case Op::AndNot64: {
        const Reg64 a = ArgGpr(i, 0);
        const Reg64 b = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g);
        if (w) {
            c.andn(d, b, a);
        } else {
            c.andn(d.cvt32(), b.cvt32(), a.cvt32());
        }
        FreeScratch();
        locked_gpr = 0;
        CapturePseudo(g, false, true);
        break;
    }
    case Op::Not32: case Op::Not64: {
        const Reg64 d = DefGpr(g, 0);
        w ? c.not_(d) : c.not_(d.cvt32());
        break;
    }
    case Op::Mul32: case Op::Mul64: {
        if (FitsImm32(i, 1, w)) {
            const Reg64 a = ArgGpr(i, 0);
            const Reg64 d = DefGpr(g);
            const int imm = static_cast<int>(Imm(i, 1));
            w ? c.imul(d, a, imm) : c.imul(d.cvt32(), a.cvt32(), imm);
            break;
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg64 b = ArgGpr(i, 1);
        w ? c.imul(d, b) : c.imul(d.cvt32(), b.cvt32());
        break;
    }
    case Op::SignedMultiplyHigh64: case Op::UnsignedMultiplyHigh64: {
        locked_gpr |= (1u << 0) | (1u << 2);  // evicting one must not move its value into the other
        EvictGpr(0);
        EvictGpr(2);
        gpr_owner[0] = kScratchOwner;
        gpr_owner[2] = kScratchOwner;
        locked_gpr |= (1u << 0) | (1u << 2);
        {
            const Reg64 a = ArgGpr(i, 0);
            c.mov(rax, a);
        }
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != 0 && r != 2) gpr_owner[r] = kFree;
        }
        locked_gpr = (1u << 0) | (1u << 2);
        const Reg64 b = ArgGpr(i, 1);
        o == O(Op::SignedMultiplyHigh64) ? c.imul(b) : c.mul(b);
        gpr_owner[0] = kFree;
        gpr_owner[2] = static_cast<int>(g);
        L(g).gpr = 2;
        L(g).defined = true;
        break;
    }
    case Op::UnsignedDiv32: case Op::UnsignedDiv64: case Op::SignedDiv32: case Op::SignedDiv64: {
        const bool is_signed = o == O(Op::SignedDiv32) || o == O(Op::SignedDiv64);
        locked_gpr |= (1u << 0) | (1u << 2);  // evicting one must not move its value into the other
        EvictGpr(0);
        EvictGpr(2);
        gpr_owner[0] = kScratchOwner;
        gpr_owner[2] = kScratchOwner;
        locked_gpr |= (1u << 0) | (1u << 2);
        {
            const Reg64 a = ArgGpr(i, 0);
            w ? c.mov(rax, a) : c.mov(eax, a.cvt32());
        }
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != 0 && r != 2) gpr_owner[r] = kFree;
        }
        locked_gpr = (1u << 0) | (1u << 2);
        const Reg64 b = ArgGpr(i, 1);
        Label div_zero, done_div;
        w ? c.test(b, b) : c.test(b.cvt32(), b.cvt32());
        c.jz(div_zero, CodeGenerator::T_AUTO);
        if (is_signed) {
            Label do_div;
            w ? c.cmp(b, -1) : c.cmp(b.cvt32(), -1);
            c.jne(do_div, CodeGenerator::T_AUTO);
            if (w) {
                c.mov(rdx, static_cast<u64>(INT64_MIN));
                c.cmp(rax, rdx);
            } else {
                c.cmp(eax, static_cast<u32>(INT32_MIN));
            }
            c.je(done_div, CodeGenerator::T_AUTO);  // rax already holds INT_MIN
            c.L(do_div);
            w ? c.cqo() : c.cdq();
            w ? c.idiv(b) : c.idiv(b.cvt32());
            c.jmp(done_div, CodeGenerator::T_AUTO);
        } else {
            c.xor_(edx, edx);
            w ? c.div(b) : c.div(b.cvt32());
            c.jmp(done_div, CodeGenerator::T_AUTO);
        }
        c.L(div_zero);
        c.xor_(eax, eax);
        c.L(done_div);
        gpr_owner[2] = kFree;
        gpr_owner[0] = static_cast<int>(g);
        L(g).gpr = 0;
        L(g).defined = true;
        break;
    }
    case Op::ReplicateBit32: case Op::ReplicateBit64: {
        const u32 bits = w ? 64 : 32;
        const u32 bit = static_cast<u32>(Imm(i, 1)) & (bits - 1);
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        if (bit < bits - 1) {
            c.shl(d_, bits - 1 - bit);
        }
        c.sar(d_, bits - 1);
        break;
    }
    case Op::RotateRightMasked32: case Op::RotateRightMasked64: {
        EvictGpr(1);
        gpr_owner[1] = kScratchOwner;
        locked_gpr |= 1u << 1;
        const Reg64 s = ArgGpr(i, 1);
        c.mov(ecx, s.cvt32());
        const Reg64 d = DefGpr(g, 0);
        w ? c.ror(d, cl) : c.ror(d.cvt32(), cl);
        break;
    }
    case Op::CRC32Castagnoli8: case Op::CRC32Castagnoli16: case Op::CRC32Castagnoli32: case Op::CRC32Castagnoli64: {
        const Reg64 v = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g, 0);
        c.mov(d.cvt32(), d.cvt32());
        switch (static_cast<Op>(o)) {
        case Op::CRC32Castagnoli8: c.crc32(d.cvt32(), v.cvt8()); break;
        case Op::CRC32Castagnoli16: c.crc32(d.cvt32(), v.cvt16()); break;
        case Op::CRC32Castagnoli32: c.crc32(d.cvt32(), v.cvt32()); break;
        default: c.crc32(d, v); break;
        }
        break;
    }
    case Op::CRC32ISO8: case Op::CRC32ISO16: case Op::CRC32ISO32: case Op::CRC32ISO64: {
        const int nbits = o == O(Op::CRC32ISO8) ? 8 : o == O(Op::CRC32ISO16) ? 16 : o == O(Op::CRC32ISO32) ? 32 : 64;
        const Reg64 v = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g, 0);
        const Reg64 cnt = ScratchGpr();
        c.mov(d.cvt32(), d.cvt32());
        if (nbits == 64 || nbits == 32) {
            c.xor_(d.cvt32(), v.cvt32());
        } else if (nbits == 16) {
            c.movzx(cnt.cvt32(), v.cvt16());
            c.xor_(d.cvt32(), cnt.cvt32());
        } else {
            c.movzx(cnt.cvt32(), v.cvt8());
            c.xor_(d.cvt32(), cnt.cvt32());
        }
        c.mov(cnt.cvt32(), nbits == 64 ? 32 : nbits);
        Label lp1, sk1;
        c.L(lp1);
        c.shr(d.cvt32(), 1);
        c.jnc(sk1, CodeGenerator::T_AUTO);
        c.xor_(d.cvt32(), 0xEDB88320u);
        c.L(sk1);
        c.sub(cnt.cvt32(), 1);
        c.jnz(lp1, CodeGenerator::T_AUTO);
        if (nbits == 64) {
            c.mov(cnt, v);
            c.shr(cnt, 32);
            c.xor_(d.cvt32(), cnt.cvt32());
            c.mov(cnt.cvt32(), 32);
            Label lp2, sk2;
            c.L(lp2);
            c.shr(d.cvt32(), 1);
            c.jnc(sk2, CodeGenerator::T_AUTO);
            c.xor_(d.cvt32(), 0xEDB88320u);
            c.L(sk2);
            c.sub(cnt.cvt32(), 1);
            c.jnz(lp2, CodeGenerator::T_AUTO);
        }
        break;
    }
    case Op::LogicalShiftLeft32: case Op::LogicalShiftLeft64: case Op::LogicalShiftRight32: case Op::LogicalShiftRight64:
    case Op::ArithmeticShiftRight32: case Op::ArithmeticShiftRight64: case Op::RotateRight32: case Op::RotateRight64: {
        if (!pseudo_of[Pos(g)].empty()) {
            return Fail("carry out of a shift");
        }
        if (!IsImm(i, 1)) {
            return Fail("shift by register");
        }
        const u32 bits = w ? 64 : 32;
        const u32 s = static_cast<u32>(Imm(i, 1) & 0xFF);
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        switch (static_cast<Op>(o)) {
        case Op::LogicalShiftLeft32: case Op::LogicalShiftLeft64:
            s >= bits ? c.xor_(d.cvt32(), d.cvt32()) : c.shl(d_, s);
            break;
        case Op::LogicalShiftRight32: case Op::LogicalShiftRight64:
            s >= bits ? c.xor_(d.cvt32(), d.cvt32()) : c.shr(d_, s);
            break;
        case Op::ArithmeticShiftRight32: case Op::ArithmeticShiftRight64:
            c.sar(d_, std::min(s, bits - 1));
            break;
        default:
            c.ror(d_, s % bits);
            break;
        }
        break;
    }
    case Op::LogicalShiftLeftMasked32: case Op::LogicalShiftLeftMasked64: case Op::LogicalShiftRightMasked32:
    case Op::LogicalShiftRightMasked64: case Op::ArithmeticShiftRightMasked32: case Op::ArithmeticShiftRightMasked64: {
        const Reg64 a = ArgGpr(i, 0);
        const Reg64 s = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g);
        const bool left = o == O(Op::LogicalShiftLeftMasked32) || o == O(Op::LogicalShiftLeftMasked64);
        const bool arith = o == O(Op::ArithmeticShiftRightMasked32) || o == O(Op::ArithmeticShiftRightMasked64);
        if (w) {
            left ? c.shlx(d, a, s) : arith ? c.sarx(d, a, s) : c.shrx(d, a, s);
        } else {
            left ? c.shlx(d.cvt32(), a.cvt32(), s.cvt32()) : arith ? c.sarx(d.cvt32(), a.cvt32(), s.cvt32()) : c.shrx(d.cvt32(), a.cvt32(), s.cvt32());
        }
        break;
    }
    case Op::IsZero32: case Op::IsZero64: {
        if (static_cast<s32>(g) == checkbit_fused) {
            break;  // fused directly into CheckBit terminal
        }
        const Reg64 x = ArgGpr(i, 0);
        w ? c.test(x, x) : c.test(x.cvt32(), x.cvt32());
        const Reg64 d = DefGpr(g);
        c.sete(d.cvt8());
        c.movzx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::TestBit: {
        if (static_cast<s32>(g) == checkbit_fused) {
            break;  // fused directly into CheckBit terminal
        }
        const Reg64 x = ArgGpr(i, 0);
        c.bt(x, static_cast<u32>(Imm(i, 1)));
        const Reg64 d = DefGpr(g);
        c.setc(d.cvt8());
        c.movzx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::LeastSignificantWord: case Op::LeastSignificantHalf: case Op::LeastSignificantByte: {
        DefGpr(g, 0);  // upper bits are don't care
        break;
    }
    case Op::MostSignificantWord: {
        const Reg64 d = DefGpr(g, 0);
        c.shr(d, 32);
        break;
    }
    case Op::MostSignificantBit: {
        const Reg64 d = DefGpr(g, 0);
        w || (I(Ref(i, 0)).type & kU64) ? c.shr(d, 63) : c.shr(d.cvt32(), 31);
        break;
    }
    case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong: {
        if (i.args[0].kind == 1) {
            const u32 r0 = Ref(i, 0);
            if (r0 >= base && r0 < base + zext_bits.size() && zext_bits[r0 - base] <= 8) {
                DefGpr(g, 0);
                break;
            }
        }
        const Reg64 d = DefGpr(g, 0);
        c.movzx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::ZeroExtendHalfToWord: case Op::ZeroExtendHalfToLong: {
        if (i.args[0].kind == 1) {
            const u32 r0 = Ref(i, 0);
            if (r0 >= base && r0 < base + zext_bits.size() && zext_bits[r0 - base] <= 16) {
                DefGpr(g, 0);
                break;
            }
        }
        const Reg64 d = DefGpr(g, 0);
        c.movzx(d.cvt32(), d.cvt16());
        break;
    }
    case Op::ZeroExtendWordToLong: {
        if (xmm_class[Pos(g)]) {
            if (i.args[0].kind == 1) {
                const u32 r0 = Ref(i, 0);
                if (r0 >= base && r0 < base + xmm_zext_bits.size() && xmm_zext_bits[r0 - base] <= 32) {
                    DefXmm(g, 0);
                    break;
                }
            }
            const Xmm x = ArgXmm(i, 0);
            const Xmm d = DefXmm(g);
            c.vinsertps(d, x, x, 0x0E);
        } else {
            if (i.args[0].kind == 1) {
                const u32 r0 = Ref(i, 0);
                if (r0 >= base && r0 < base + zext_bits.size() && zext_bits[r0 - base] <= 32) {
                    DefGpr(g, 0);
                    break;
                }
            }
            const Reg64 d = DefGpr(g, 0);
            c.mov(d.cvt32(), d.cvt32());
        }
        break;
    }
    case Op::SignExtendByteToWord: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::SignExtendHalfToWord: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d.cvt32(), d.cvt16());
        break;
    }
    case Op::SignExtendByteToLong: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d, d.cvt8());
        break;
    }
    case Op::SignExtendHalfToLong: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d, d.cvt16());
        break;
    }
    case Op::SignExtendWordToLong: {
        const Reg64 d = DefGpr(g, 0);
        c.movsxd(d, d.cvt32());
        break;
    }
    case Op::ZeroExtendLongToQuad: {
        if (skip_xmm_zext[Pos(g)]) {
            DefXmm(g, 0);
            break;
        }
        const Xmm x = ArgXmm(i, 0);  // XMM class or moved
        const Xmm d = DefXmm(g);
        c.vmovq(d, x);
        break;
    }
    case Op::ExtractRegister32: case Op::ExtractRegister64: {
        const u32 lsb = static_cast<u32>(Imm(i, 2));
        const Reg64 d = DefGpr(g, 0);
        if (lsb && i.args[0].kind == 1 && i.args[1].kind == 1 && Ref(i, 0) == Ref(i, 1)) {
            w ? c.ror(d, lsb) : c.ror(d.cvt32(), lsb);
        } else if (lsb != 0) {
            const Reg64 b = ArgGpr(i, 1);
            w ? c.shrd(d, b, lsb) : c.shrd(d.cvt32(), b.cvt32(), lsb);
        } else if (!w) {
            c.mov(d.cvt32(), d.cvt32());  // EXTR W, #0 = Wm: the upper half must be zero
        }
        break;
    }
    case Op::ByteReverseHalf: {
        const Reg64 d = DefGpr(g, 0);
        c.rol(d.cvt16(), 8);
        c.movzx(d.cvt32(), d.cvt16());
        break;
    }
    case Op::ByteReverseWord: case Op::ByteReverseDual: {
        const Reg64 d = DefGpr(g, 0);
        w ? c.bswap(d) : c.bswap(d.cvt32());
        break;
    }
    case Op::CountLeadingZeros32: case Op::CountLeadingZeros64: {
        const Reg64 x = ArgGpr(i, 0);
        const Reg64 d = DefGpr(g);
        w ? c.lzcnt(d, x) : c.lzcnt(d.cvt32(), x.cvt32());
        break;
    }
    case Op::Pack2x32To1x64: {
        const Reg64 hi = ArgGpr(i, 1);
        const Reg64 t = ScratchGpr();
        c.mov(t.cvt32(), hi.cvt32());
        c.shl(t, 32);
        const Reg64 d = DefGpr(g, 0);
        c.mov(d.cvt32(), d.cvt32());
        c.or_(d, t);
        break;
    }
    case Op::MaxSigned32: case Op::MaxSigned64: case Op::MinSigned32: case Op::MinSigned64: case Op::MaxUnsigned32:
    case Op::MaxUnsigned64: case Op::MinUnsigned32: case Op::MinUnsigned64: {
        const Reg64 b = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g, 0);
        w ? c.cmp(d, b) : c.cmp(d.cvt32(), b.cvt32());
        CC cc = kL;
        switch (static_cast<Op>(o)) {
        case Op::MaxSigned32: case Op::MaxSigned64: cc = kL; break;
        case Op::MinSigned32: case Op::MinSigned64: cc = kG; break;
        case Op::MaxUnsigned32: case Op::MaxUnsigned64: cc = kB; break;
        default: cc = kA; break;
        }
        Cmov(cc, d, b);
        break;
    }
    // ---- memory
    case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64: case Op::A64ReadMemory128: {
        int bytes = 16;
        switch (static_cast<Op>(o)) {
        case Op::A64ReadMemory8: bytes = 1; break;
        case Op::A64ReadMemory16: bytes = 2; break;
        case Op::A64ReadMemory32: bytes = 4; break;
        case Op::A64ReadMemory64: bytes = 8; break;
        default: break;
        }
        if (o == O(Op::A64ReadMemory64) && ldp_pair[Pos(g)].hx >= 0) {
            const LdpPair& lp = ldp_pair[Pos(g)];
            const Reg64 va = ValGpr(lp.base_ref);
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(X(lp.hx), Mem(va, 128, lp.disp1));
            EmitFastmemLoadFallback(trap_off, va, lp.disp1, 16, true, lp.hx);
            Alias(g, lp.hx, true, 0);
            Alias(base + static_cast<u32>(lp.k2), lp.hx, true, 1);
            break;
        }
        if (o == O(Op::A64ReadMemory64) && ldp_mem_pair[Pos(g)].g_lo >= 0) {
            const MemGprPair& mp = ldp_mem_pair[Pos(g)];
            const Reg64 va = ValGpr(mp.base_ref);
            const Xmm tmp = ScratchXmm();
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(tmp, Mem(va, 128, mp.disp1));
            EmitFastmemLoadFallback(trap_off, va, mp.disp1, 16, true, tmp.getIdx());
            if (mp.swap) c.vpshufd(tmp, tmp, 0x4E);
            c.vmovups(ptr[r15 + GprOffset(mp.g_lo)], tmp);
            break;
        }
        const auto [va, disp] = MemOperand(i, bytes, false);
        if (o == O(Op::A64ReadMemory64) && mem64_to_xmm_gpr[Pos(g)] >= 0) {
            const int hx = gpr_xmm_pin[mem64_to_xmm_gpr[Pos(g)]];
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovq(X(hx), Mem(va, 64, disp));
            EmitFastmemLoadFallback(trap_off, va, disp, 8, true, hx);
            Alias(g, hx, true, 0);
            break;
        }
        if (o == O(Op::A64ReadMemory128)) {
            if (direct_pin_q[Pos(g)] >= 0) {
                const Xmm d = X(q_pin[direct_pin_q[Pos(g)]]);
                const u32 trap_off = static_cast<u32>(c.getSize());
                c.vmovups(d, Mem(va, 128, disp));
                EmitFastmemLoadFallback(trap_off, va, disp, 16, true, d.getIdx());
                if (last[Pos(g)] > Pos(g) + 1) {
                    Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
                }
            } else {
                const Xmm d = DefXmm(g);
                const u32 trap_off = static_cast<u32>(c.getSize());
                c.vmovups(d, Mem(va, 128, disp));
                EmitFastmemLoadFallback(trap_off, va, disp, 16, true, d.getIdx());
            }
        } else if (xmm_class[Pos(g)]) {
            const bool to_pin_q = direct_pin_q[Pos(g)] >= 0;
            const Xmm d = to_pin_q ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);
            const u32 trap_off = static_cast<u32>(c.getSize());
            o == O(Op::A64ReadMemory64) ? c.vmovq(d, Mem(va, 64, disp)) : c.vmovd(d, Mem(va, 32, disp));
            EmitFastmemLoadFallback(trap_off, va, disp, bytes, true, d.getIdx());
            if (to_pin_q && last[Pos(g)] > Pos(g) + 1) {
                Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
            }
        } else if (direct_pin_gpr[Pos(g)] >= 0) {
            const Reg64 d = R(gpr_pin[direct_pin_gpr[Pos(g)]]);
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (static_cast<Op>(o)) {
            case Op::A64ReadMemory8: c.movzx(d.cvt32(), Mem(va, 8, disp)); break;
            case Op::A64ReadMemory16: c.movzx(d.cvt32(), Mem(va, 16, disp)); break;
            case Op::A64ReadMemory32: c.mov(d.cvt32(), Mem(va, 32, disp)); break;
            default: c.mov(d, Mem(va, 64, disp)); break;
            }
            EmitFastmemLoadFallback(trap_off, va, disp, bytes, false, d.getIdx());
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[direct_pin_gpr[Pos(g)]], false);
            }
        } else {
            const Reg64 d = DefGpr(g);
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (static_cast<Op>(o)) {
            case Op::A64ReadMemory8: c.movzx(d.cvt32(), Mem(va, 8, disp)); break;
            case Op::A64ReadMemory16: c.movzx(d.cvt32(), Mem(va, 16, disp)); break;
            case Op::A64ReadMemory32: c.mov(d.cvt32(), Mem(va, 32, disp)); break;
            default: c.mov(d, Mem(va, 64, disp)); break;
            }
            EmitFastmemLoadFallback(trap_off, va, disp, bytes, false, d.getIdx());
        }
        break;
    }
    case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32: case Op::A64WriteMemory64: case Op::A64WriteMemory128: {
        if (o == O(Op::A64WriteMemory64) && stp_pair[Pos(g)].hx >= 0) {
            const StpPair& sp = stp_pair[Pos(g)];
            const Reg64 va = ValGpr(sp.base_ref);
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(Mem(va, 128, sp.disp1), X(sp.hx));
            EmitFastmemStoreFallback(trap_off, va, sp.disp1, 16, 1, sp.hx, 0);
            for (int r : kFreeGpr) {
                if (gpr_owner[r] == kScratchOwner && r != va.getIdx()) {
                    gpr_owner[r] = kFree;
                }
            }
            locked_gpr = (gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u;
            StoreTracked(i, va, 16, sp.disp1 + 8);
            break;
        }
        if (o == O(Op::A64WriteMemory64) && stp_mem_pair[Pos(g)].g_lo >= 0) {
            const MemGprPair& mp = stp_mem_pair[Pos(g)];
            const Reg64 va = ValGpr(mp.base_ref);
            const Xmm tmp = ScratchXmm();
            c.vmovups(tmp, ptr[r15 + GprOffset(mp.g_lo)]);
            if (mp.swap) c.vpshufd(tmp, tmp, 0x4E);
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(Mem(va, 128, mp.disp1), tmp);
            EmitFastmemStoreFallback(trap_off, va, mp.disp1, 16, 1, tmp.getIdx(), 0);
            for (int r : kFreeGpr) {
                if (gpr_owner[r] == kScratchOwner && r != va.getIdx()) {
                    gpr_owner[r] = kFree;
                }
            }
            locked_gpr = (gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u;
            StoreTracked(i, va, 16, mp.disp1 + 8);
            break;
        }
        const u64 acc = Imm(i, 3);
        int bytes = 16;
        switch (static_cast<Op>(o)) {
        case Op::A64WriteMemory8: bytes = 1; break;
        case Op::A64WriteMemory16: bytes = 2; break;
        case Op::A64WriteMemory32: bytes = 4; break;
        case Op::A64WriteMemory64: bytes = 8; break;
        default: break;
        }
        const auto [va, disp] = MemOperand(i, bytes, true);
        if (acc == 5 || acc == 6) {
            c.mfence();
        }
        const bool vx = i.args[2].kind == 1 &&
                        (bytes == 16 || (bytes == 8 && L(Ref(i, 2)).xmm >= 0) ||
                         (bytes == 4 && L(Ref(i, 2)).xmm >= 0 && L(Ref(i, 2)).xmm_lane == 0));
        if (vx) {
            const Xmm v = ValXmm(Ref(i, 2));
            const u32 trap_off = static_cast<u32>(c.getSize());
            if (bytes == 8 && L(Ref(i, 2)).xmm_lane == 1) {
                c.vpextrq(Mem(va, 64, disp), v, 1);
                EmitFastmemStoreFallback(trap_off, va, disp, 8, 2, v.getIdx(), 0);
            } else {
                bytes == 16 ? c.vmovups(Mem(va, 128, disp), v) : bytes == 8 ? c.vmovq(Mem(va, 64, disp), v) : c.vmovd(Mem(va, 32, disp), v);
                EmitFastmemStoreFallback(trap_off, va, disp, bytes, 1, v.getIdx(), 0);
            }
        } else if (IsImm(i, 2) && bytes <= 4) {
            const u32 im = static_cast<u32>(Imm(i, 2));
            const u32 trap_off = static_cast<u32>(c.getSize());
            bytes == 1 ? c.mov(Mem(va, 8, disp), im & 0xFF) : bytes == 2 ? c.mov(Mem(va, 16, disp), im & 0xFFFF) : c.mov(Mem(va, 32, disp), im);
            EmitFastmemStoreFallback(trap_off, va, disp, bytes, 3, 0, im);
        } else {
            const Reg64 v = ArgGpr(i, 2);
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (bytes) {
            case 1: c.mov(Mem(va, 8, disp), v.cvt8()); break;
            case 2: c.mov(Mem(va, 16, disp), v.cvt16()); break;
            case 4: c.mov(Mem(va, 32, disp), v.cvt32()); break;
            default: c.mov(Mem(va, 64, disp), v); break;
            }
            EmitFastmemStoreFallback(trap_off, va, disp, bytes, 0, v.getIdx(), 0);
        }
        // Value v is already written; release non-va scratch GPRs so StoreTracked needs at most 3 GPRs.
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != va.getIdx()) {
                gpr_owner[r] = kFree;
            }
        }
        locked_gpr = (gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u;
        StoreTracked(i, va, bytes, disp);
        break;
    }
    // ---- scalar floating point (XMM class values, or moved in)
    case Op::FPAdd32: case Op::FPAdd64: case Op::FPSub32: case Op::FPSub64: case Op::FPMul32: case Op::FPMul64: case Op::FPDiv32:
    case Op::FPDiv64: case Op::FPMulAdd32: case Op::FPMulAdd64: case Op::FPMulSub32: case Op::FPMulSub64: {
        const bool wide = w;
        const bool three = o == O(Op::FPMulAdd32) || o == O(Op::FPMulAdd64) || o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64);
        const bool is_sub_fma = o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64);
        const FpMemFold& mf = fp_mem_fold[Pos(g)];
        const auto can_reuse_xmm = [&](int arg) -> bool {
            if (i.args[arg].kind != 1) return false;
            const u32 v = Ref(i, arg);
            const Loc& l = L(v);
            return l.xmm >= 0 && !l.alias && last[v - base] == Pos(g) && xmm_owner[l.xmm] == static_cast<int>(v);
        };
        Xmm d = xmm0;
        if (opts.fast_nan && mf.load_ref != ~0u) {
            const InstRec& li = I(mf.load_ref);
            const auto [va, disp] = MemOperand(li, wide ? 8 : 4, false);
            const Address mem = Mem(va, wide ? 64 : 32, disp);
            if (!three) {
                const int other = 1 - mf.arg_idx;
                const Xmm a = ArgXmm(i, other);
                d = DefXmm(g);
                switch (static_cast<Op>(o)) {
                case Op::FPAdd32: c.vaddss(d, a, mem); break;
                case Op::FPAdd64: c.vaddsd(d, a, mem); break;
                case Op::FPSub32: c.vsubss(d, a, mem); break;
                case Op::FPSub64: c.vsubsd(d, a, mem); break;
                case Op::FPMul32: c.vmulss(d, a, mem); break;
                case Op::FPMul64: c.vmulsd(d, a, mem); break;
                case Op::FPDiv32: c.vdivss(d, a, mem); break;
                default: c.vdivsd(d, a, mem); break;
                }
            } else if (mf.arg_idx == 0) {
                // a in mem: d = ±b*c + [mem] -> vfmadd213*(d=b, c, [mem])
                const int r_arg = can_reuse_xmm(1) ? 1 : (can_reuse_xmm(2) ? 2 : 1);
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm oreg = ArgXmm(i, o_arg);
                d = DefXmm(g, r_arg);
                if (is_sub_fma) {
                    wide ? c.vfnmadd213sd(d, oreg, mem) : c.vfnmadd213ss(d, oreg, mem);
                } else {
                    wide ? c.vfmadd213sd(d, oreg, mem) : c.vfmadd213ss(d, oreg, mem);
                }
            } else {
                // b or c in mem: d = a ± reg*[mem] -> vfmadd231*(d=a, reg, [mem])
                const int o_arg = (mf.arg_idx == 2) ? 1 : 2;
                const Xmm oreg = ArgXmm(i, o_arg);
                d = DefXmm(g, 0);
                if (is_sub_fma) {
                    wide ? c.vfnmadd231sd(d, oreg, mem) : c.vfnmadd231ss(d, oreg, mem);
                } else {
                    wide ? c.vfmadd231sd(d, oreg, mem) : c.vfmadd231ss(d, oreg, mem);
                }
            }
        } else if (opts.fast_nan && three) {
            if (can_reuse_xmm(0)) {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                d = DefXmm(g, 0);
                if (is_sub_fma) {
                    wide ? c.vfnmadd231sd(d, b, cc) : c.vfnmadd231ss(d, b, cc);
                } else {
                    wide ? c.vfmadd231sd(d, b, cc) : c.vfmadd231ss(d, b, cc);
                }
            } else if (can_reuse_xmm(1) || can_reuse_xmm(2)) {
                const int r_arg = can_reuse_xmm(1) ? 1 : 2;
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm a = ArgXmm(i, 0);
                const Xmm oreg = ArgXmm(i, o_arg);
                d = DefXmm(g, r_arg);
                if (is_sub_fma) {
                    wide ? c.vfnmadd213sd(d, oreg, a) : c.vfnmadd213ss(d, oreg, a);
                } else {
                    wide ? c.vfmadd213sd(d, oreg, a) : c.vfmadd213ss(d, oreg, a);
                }
            } else {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                d = DefXmm(g, 0);
                if (is_sub_fma) {
                    wide ? c.vfnmadd231sd(d, b, cc) : c.vfnmadd231ss(d, b, cc);
                } else {
                    wide ? c.vfmadd231sd(d, b, cc) : c.vfmadd231ss(d, b, cc);
                }
            }
        } else {
            const Xmm a = ArgXmm(i, 0);
            const Xmm b = ArgXmm(i, 1);
            const Xmm cc = three ? ArgXmm(i, 2) : b;
            d = DefXmm(g);  // operands stay intact for the NaN path
            if (three) {
                c.vmovaps(d, a);
            }
            switch (static_cast<Op>(o)) {
            case Op::FPAdd32: c.vaddss(d, a, b); break;
            case Op::FPAdd64: c.vaddsd(d, a, b); break;
            case Op::FPSub32: c.vsubss(d, a, b); break;
            case Op::FPSub64: c.vsubsd(d, a, b); break;
            case Op::FPMul32: c.vmulss(d, a, b); break;
            case Op::FPMul64: c.vmulsd(d, a, b); break;
            case Op::FPDiv32: c.vdivss(d, a, b); break;
            case Op::FPDiv64: c.vdivsd(d, a, b); break;
            case Op::FPMulAdd32: c.vfmadd231ss(d, b, cc); break;
            case Op::FPMulAdd64: c.vfmadd231sd(d, b, cc); break;
            case Op::FPMulSub32: c.vfnmadd231ss(d, b, cc); break;
            default: c.vfnmadd231sd(d, b, cc); break;
            }
            if (!opts.fast_nan) {
                NanFixScalar(g, d, wide, three ? 3 : 2, o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64));
            }
        }
        if (!xmm_class[Pos(g)]) {  // the integer view is wanted: keep it in a GPR
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            c.vmovq(r, d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPCompare32: case Op::FPCompare64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        o == O(Op::FPCompare64) ? c.vucomisd(a, b) : c.vucomiss(a, b);
        const Reg64 d = DefGpr(g);
        const Reg64 t = ScratchGpr();
        c.mov(d.cvt32(), 0x20000000u);  // GT: C=1
        c.mov(t.cvt32(), 0x60000000u);  // EQ: Z=1, C=1
        c.cmove(d.cvt32(), t.cvt32());
        c.mov(t.cvt32(), 0x80000000u);  // LT: N=1
        c.cmovb(d.cvt32(), t.cvt32());
        c.mov(t.cvt32(), 0x30000000u);  // Unordered: C=1, V=1
        c.cmovp(d.cvt32(), t.cvt32());
        break;
    }
    case Op::FPNeg32: case Op::FPNeg64: case Op::FPAbs32: case Op::FPAbs64: {
        const bool is_neg = o == O(Op::FPNeg32) || o == O(Op::FPNeg64);
        const bool is_64 = o == O(Op::FPNeg64) || o == O(Op::FPAbs64);
        const u64 mask = is_64 ? (is_neg ? 0x8000000000000000ull : 0x7FFFFFFFFFFFFFFFull)
                               : (is_neg ? 0x80000000ull : 0x7FFFFFFFull);
        if (xmm_class[Pos(g)]) {
            const Xmm x = ArgXmm(i, 0);
            const Xmm k = ScratchXmm();
            const Reg64 t = ScratchGpr();
            if (is_64) {
                c.mov(t, mask);
                c.vmovq(k, t);
            } else {
                c.mov(t.cvt32(), static_cast<u32>(mask));
                c.vmovd(k, t.cvt32());
            }
            const Xmm d = DefXmm(g);
            if (is_neg) {
                is_64 ? c.vxorpd(d, x, k) : c.vxorps(d, x, k);
            } else {
                is_64 ? c.vandpd(d, x, k) : c.vandps(d, x, k);
            }
        } else {
            const Reg64 d = DefGpr(g, 0);
            if (is_64) {
                const Reg64 t = ScratchGpr();
                c.mov(t, mask);
                is_neg ? c.xor_(d, t) : c.and_(d, t);
            } else {
                is_neg ? c.xor_(d.cvt32(), static_cast<u32>(mask)) : c.and_(d.cvt32(), static_cast<u32>(mask));
            }
        }
        break;
    }
    case Op::FPRecipEstimate32: {
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        {
            Label cold, back;
            c.jmp(cold, CodeGenerator::T_NEAR);
            c.L(back);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), 1, FpHelper::Info(FpHelper::kRecipEst, 32, true));
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPRSqrtEstimate32: case Op::FPRSqrtEstimate64: {
        const bool wide = o == O(Op::FPRSqrtEstimate64);
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        {
            Label cold, back;
            c.jmp(cold, CodeGenerator::T_NEAR);
            c.L(back);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), wide ? 2 : 1, FpHelper::Info(FpHelper::kRSqrtEst, wide ? 64 : 32, true));
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPVectorRoundInt32: case Op::FPVectorRoundInt64:
    case Op::FPRoundInt32: case Op::FPRoundInt64: {
        const bool vec = o == O(Op::FPVectorRoundInt32) || o == O(Op::FPVectorRoundInt64);
        const bool wide = o == O(Op::FPRoundInt64) || o == O(Op::FPVectorRoundInt64);
        const u32 rounding = static_cast<u32>(Imm(i, 1));
        static const u8 mode[4] = {0, 2, 1, 3};  // nearest, +inf, -inf, towards zero
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (rounding >= 4) {
            Label cold, back;
            c.jmp(cold, CodeGenerator::T_NEAR);
            c.L(back);
            const u64 info = FpHelper::Info(FpHelper::kRoundInt, wide ? 64 : 32, !vec) |
                             (u64{rounding} << FpHelper::kRoundShift) | (Imm(i, 2) << FpHelper::kFbitsShift);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), vec ? 0 : wide ? 2 : 1, info);
        } else if (vec) {
            wide ? c.vroundpd(d, x, mode[rounding]) : c.vroundps(d, x, mode[rounding]);
        } else {
            wide ? c.vroundsd(d, x, x, mode[rounding]) : c.vroundss(d, x, x, mode[rounding]);
        }
        if (!vec && !xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPSqrt32: case Op::FPSqrt64: {
        const bool wide = o == O(Op::FPSqrt64);
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        wide ? c.vsqrtsd(d, x, x) : c.vsqrtss(d, x, x);
        if (!opts.fast_nan) {
            NanFixScalar(g, d, wide, 1);
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPMin32: case Op::FPMin64: case Op::FPMax32: case Op::FPMax64:
    case Op::FPMinNumeric32: case Op::FPMinNumeric64: case Op::FPMaxNumeric32: case Op::FPMaxNumeric64: {
        const bool wide = o == O(Op::FPMin64) || o == O(Op::FPMax64) || o == O(Op::FPMinNumeric64) || o == O(Op::FPMaxNumeric64);
        const bool is_max = o == O(Op::FPMax32) || o == O(Op::FPMax64) || o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64);
        const bool numeric = o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) || o == O(Op::FPMaxNumeric32) ||
                             o == O(Op::FPMaxNumeric64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm eq = ScratchXmm();
        const Xmm z = ScratchXmm();  // before the first jump to cold: an allocation may spill
        const Xmm d = DefXmm(g);
        Label cold, back;
        wide ? c.vucomisd(a, b) : c.vucomiss(a, b);
        c.jp(cold, CodeGenerator::T_NEAR);  // a NaN operand: ARM NaN rules
        if (is_max) {
            wide ? c.vmaxsd(d, a, b) : c.vmaxss(d, a, b);
        } else {
            wide ? c.vminsd(d, a, b) : c.vminss(d, a, b);
        }
        // equal operands (+0 and -0): max ands the bits, min ors them
        wide ? c.vcmpeqsd(eq, a, b) : c.vcmpeqss(eq, a, b);
        is_max ? c.vandps(z, a, b) : c.vorps(z, a, b);
        c.vblendvps(d, d, z, eq);
        // Under FPCR.FZ (MXCSR DAZ+FTZ=1), multiply by 1.0 to flush a surviving denormal operand
        // while preserving sign; bit-exact no-op under FPCR=0.
        if (wide) {
            c.vpcmpeqq(z, z, z);
            c.vpsrlq(z, z, 54);
            c.vpsllq(z, z, 52);
            c.vmulsd(d, d, z);
        } else {
            c.vpcmpeqd(z, z, z);
            c.vpsrld(z, z, 25);
            c.vpslld(z, z, 23);
            c.vmulss(d, d, z);
        }
        c.L(back);
        FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), wide ? 2 : 1,
               FpHelper::Info(static_cast<FpHelper::Op>(is_max ? (numeric ? FpHelper::kMaxNum : FpHelper::kMax)
                                                               : (numeric ? FpHelper::kMinNum : FpHelper::kMin)),
                              wide ? 64 : 32, true));
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPDoubleToSingle: case Op::FPSingleToDouble: {
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        const u32 conv_rounding = o == O(Op::FPDoubleToSingle) && i.nargs > 1 ? static_cast<u32>(Imm(i, 1)) : 0;
        if (conv_rounding != 0) {
            Label cold, back;
            c.jmp(cold, CodeGenerator::T_NEAR);
            c.L(back);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), 1,
                   FpHelper::Info(FpHelper::kDoubleToSingle, 64, true) | (u64{conv_rounding} << FpHelper::kRoundShift));
        } else {
            o == O(Op::FPDoubleToSingle) ? c.vcvtsd2ss(d, x, x) : c.vcvtss2sd(d, x, x);
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            c.vmovq(r, d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPFixedU32ToSingle: case Op::FPFixedS32ToSingle:
    case Op::FPFixedU32ToDouble: case Op::FPFixedS32ToDouble:
    case Op::FPFixedU64ToSingle: case Op::FPFixedS64ToSingle:
    case Op::FPFixedU64ToDouble: case Op::FPFixedS64ToDouble: {
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const bool to_dbl = o == O(Op::FPFixedU32ToDouble) || o == O(Op::FPFixedS32ToDouble) ||
                            o == O(Op::FPFixedU64ToDouble) || o == O(Op::FPFixedS64ToDouble);
        const bool is_u = o == O(Op::FPFixedU32ToSingle) || o == O(Op::FPFixedU32ToDouble) ||
                          o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedU64ToDouble);
        const bool src64 = o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedS64ToSingle) ||
                           o == O(Op::FPFixedU64ToDouble) || o == O(Op::FPFixedS64ToDouble);
        const Reg64 x = ArgGpr(i, 0);
        const Reg64 t = ScratchGpr();
        const Xmm d = DefXmm(g);
        c.vxorps(d, d, d);
        if (!src64) {
            if (is_u) {
                c.mov(t.cvt32(), x.cvt32());
                to_dbl ? c.vcvtsi2sd(d, d, t) : c.vcvtsi2ss(d, d, t);
            } else {
                to_dbl ? c.vcvtsi2sd(d, d, x.cvt32()) : c.vcvtsi2ss(d, d, x.cvt32());
            }
        } else if (!is_u) {
            to_dbl ? c.vcvtsi2sd(d, d, x) : c.vcvtsi2ss(d, d, x);
        } else {
            // Unsigned 64-bit -> float/double: allocate scratch before branching so any eviction runs on both paths.
            const Reg64 t2 = ScratchGpr();
            Label big_u, done_u;
            c.test(x, x);
            c.js(big_u, CodeGenerator::T_AUTO);
            to_dbl ? c.vcvtsi2sd(d, d, x) : c.vcvtsi2ss(d, d, x);
            c.jmp(done_u, CodeGenerator::T_AUTO);
            c.L(big_u);
            c.mov(t, x);
            c.mov(t2, x);
            c.shr(t, 1);
            c.and_(t2.cvt32(), 1);
            c.or_(t, t2);
            to_dbl ? c.vcvtsi2sd(d, d, t) : c.vcvtsi2ss(d, d, t);
            to_dbl ? c.vaddsd(d, d, d) : c.vaddss(d, d, d);
            c.L(done_u);
        }
        if (fbits != 0) {
            const Xmm k = ScratchXmm();
            if (to_dbl) {
                const double s = std::ldexp(1.0, -static_cast<int>(fbits));
                u64 bits;
                std::memcpy(&bits, &s, 8);
                c.mov(t, bits);
                c.vmovq(k, t);
                c.vmulsd(d, d, k);
            } else {
                const float s = std::ldexp(1.0f, -static_cast<int>(fbits));
                u32 bits;
                std::memcpy(&bits, &s, 4);
                c.mov(t.cvt32(), bits);
                c.vmovd(k, t.cvt32());
                c.vmulss(d, d, k);
            }
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            to_dbl ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPSingleToFixedS32: case Op::FPSingleToFixedS64: case Op::FPSingleToFixedU32: case Op::FPSingleToFixedU64:
    case Op::FPDoubleToFixedS32: case Op::FPDoubleToFixedS64: case Op::FPDoubleToFixedU32: case Op::FPDoubleToFixedU64: {
        // Inline when the 64-bit truncation is exact and in range; NaN, out of range, ties away from
        // zero go to the helper (FP::FPToFixed: saturation, NaN -> 0)
        const bool from_dbl = o == O(Op::FPDoubleToFixedS32) || o == O(Op::FPDoubleToFixedS64) ||
                              o == O(Op::FPDoubleToFixedU32) || o == O(Op::FPDoubleToFixedU64);
        const bool dst64 = o == O(Op::FPSingleToFixedS64) || o == O(Op::FPSingleToFixedU64) ||
                           o == O(Op::FPDoubleToFixedS64) || o == O(Op::FPDoubleToFixedU64);
        const bool is_u = o == O(Op::FPSingleToFixedU32) || o == O(Op::FPSingleToFixedU64) ||
                          o == O(Op::FPDoubleToFixedU32) || o == O(Op::FPDoubleToFixedU64);
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const u32 rounding = static_cast<u32>(Imm(i, 2));
        const Xmm x0 = ArgXmm(i, 0);
        const Xmm x = ScratchXmm();
        const Reg64 t = ScratchGpr();
        const Reg64 d = DefGpr(g);
        Label cold, back;
        if (rounding > 3) {
            c.jmp(cold, CodeGenerator::T_NEAR);
        } else {
            c.vmovaps(x, x0);
            if (fbits != 0) {
                const Xmm k = ScratchXmm();
                if (from_dbl) {
                    const double sc = std::ldexp(1.0, static_cast<int>(fbits));
                    u64 bits;
                    std::memcpy(&bits, &sc, 8);
                    c.mov(t, bits);
                    c.vmovq(k, t);
                    c.vmulsd(x, x, k);
                } else {
                    const float sc = std::ldexp(1.0f, static_cast<int>(fbits));
                    u32 bits;
                    std::memcpy(&bits, &sc, 4);
                    c.mov(t.cvt32(), bits);
                    c.vmovd(k, t.cvt32());
                    c.vmulss(x, x, k);
                }
            }
            if (rounding != 3) {
                static const u8 mode[3] = {0, 2, 1};  // nearest, +inf, -inf
                from_dbl ? c.vroundsd(x, x, x, mode[rounding]) : c.vroundss(x, x, x, mode[rounding]);
            }
            from_dbl ? c.vcvttsd2si(d, x) : c.vcvttss2si(d, x);  // NaN / overflow: INT64_MIN
            if (!dst64 && !is_u) {
                c.movsxd(t, d.cvt32());
                c.cmp(t, d);
                c.jne(cold, CodeGenerator::T_NEAR);
                c.mov(d.cvt32(), d.cvt32());
            } else if (!dst64) {
                c.mov(t.cvt32(), d.cvt32());
                c.cmp(t, d);
                c.jne(cold, CodeGenerator::T_NEAR);
            } else if (!is_u) {
                c.mov(t, d);
                c.neg(t);
                c.jo(cold, CodeGenerator::T_NEAR);
            } else {
                c.test(d, d);
                c.js(cold, CodeGenerator::T_NEAR);
            }
        }
        c.L(back);
        FpCold(cold, back, {x0.getIdx()}, d.getIdx(), 3,
               FpHelper::Info(FpHelper::kToFixed, from_dbl ? 64 : 32, true) | (u64{fbits} << FpHelper::kFbitsShift) |
                   (u64{rounding} << FpHelper::kRoundShift) | (is_u ? FpHelper::kUnsigned : 0) | (dst64 ? FpHelper::kDst64 : 0));
        break;
    }
    // ---- vectors
    case Op::ZeroVector:
        break;  // materialized on demand via is_zero_vec
    case Op::VectorGetElement8: case Op::VectorGetElement16: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm v = ArgXmm(i, 0);
        const Reg64 d = DefGpr(g);
        o == O(Op::VectorGetElement8) ? c.vpextrb(d.cvt32(), v, lane) : c.vpextrw(d.cvt32(), v, lane);
        break;
    }
    case Op::VectorSetElement8: case Op::VectorSetElement16: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Reg64 x = ArgGpr(i, 2);
        const Xmm d = DefXmm(g);
        o == O(Op::VectorSetElement8) ? c.vpinsrb(d, a, x.cvt32(), lane) : c.vpinsrw(d, a, x.cvt32(), lane);
        break;
    }
    case Op::VectorGreaterS8: case Op::VectorGreaterS16: case Op::VectorGreaterS32: case Op::VectorGreaterS64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorGreaterS8: c.vpcmpgtb(d, a, b); break;
        case Op::VectorGreaterS16: c.vpcmpgtw(d, a, b); break;
        case Op::VectorGreaterS32: c.vpcmpgtd(d, a, b); break;
        default: c.vpcmpgtq(d, a, b); break;
        }
        break;
    }
    case Op::VectorGetElement32: case Op::VectorGetElement64: {
        if (skip_vec_op[Pos(g)]) {
            break;
        }
        const u8 lane = static_cast<u8>(Imm(i, 1));
        if (xmm_class[Pos(g)]) {  // lane 0, kept in XMM
            if (i.args[0].kind == 1) {
                const u32 src = Ref(i, 0);
                const Loc& sl = L(src);
                if (sl.alias && sl.xmm >= 0) {
                    int pinned_q = -1;
                    for (const auto& [qq, hh] : kGlobalXmmPins) {
                        if (hh == sl.xmm) { pinned_q = qq; break; }
                    }
                    bool safe = pinned_q >= 0;
                    for (int j = Pos(g) + 1; safe && j <= last[Pos(g)] && j < static_cast<int>(loc.size()); ++j) {
                        const InstRec& wr = fn.insts[base + j];
                        if (IsGuestWrite(wr) && GuestQOf(wr) == pinned_q) safe = false;
                    }
                    if (safe) {
                        Alias(g, sl.xmm, true);
                        break;
                    }
                }
            }
            DefXmm(g, 0);
            break;
        }
        const Xmm v = ArgXmm(i, 0);
        const Reg64 d = DefGpr(g);
        if (o == O(Op::VectorGetElement32)) {
            lane == 0 ? c.vmovd(d.cvt32(), v) : c.vpextrd(d.cvt32(), v, lane);
        } else {
            lane == 0 ? c.vmovq(d, v) : c.vpextrq(d, v, lane);
        }
        break;
    }
    case Op::VectorSetElement32: case Op::VectorSetElement64: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        if (o == O(Op::VectorSetElement32) && vec_elem_fold[Pos(g)].vec_ref != ~0u) {
            const VecElemFold& vf = vec_elem_fold[Pos(g)];
            const Xmm v = ValXmm(vf.vec_ref);
            const Xmm d = DefXmm(g);
            if (i.args[0].kind == 1 && IsZeroVec(Ref(i, 0))) {
                const u8 zmask = static_cast<u8>(0x0Fu ^ (1u << lane));
                c.vinsertps(d, v, v, static_cast<u8>((vf.src_lane << 6) | (lane << 4) | zmask));
            } else {
                const Xmm a = ArgXmm(i, 0);
                c.vinsertps(d, a, v, static_cast<u8>((vf.src_lane << 6) | (lane << 4)));
            }
            break;
        }
        const Xmm a = ArgXmm(i, 0);
        const bool vx = i.args[2].kind == 1 && (L(Ref(i, 2)).xmm >= 0 || IsZeroVec(Ref(i, 2)));
        if (vx) {
            const Xmm x = ValXmm(Ref(i, 2));
            const Xmm d = DefXmm(g);
            if (o == O(Op::VectorSetElement32)) {
                c.vinsertps(d, a, x, static_cast<u8>(lane << 4));
            } else if (lane == 0) {
                c.vmovsd(d, a, x);
            } else {
                c.vmovlhps(d, a, x);
            }
        } else {
            const Reg64 x = ArgGpr(i, 2);
            const Xmm d = DefXmm(g);
            o == O(Op::VectorSetElement32) ? c.vpinsrd(d, a, x.cvt32(), lane) : c.vpinsrq(d, a, x, lane);
        }
        break;
    }
    case Op::VectorBroadcast8: case Op::VectorBroadcast16: {
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        o == O(Op::VectorBroadcast8) ? c.vpbroadcastb(d, v) : c.vpbroadcastw(d, v);
        break;
    }
    case Op::VectorBroadcast32: case Op::VectorBroadcast64: {
        if (is_zero_vec[Pos(g)]) {
            break;  // materialized on demand via vxorps
        }
        const bool vx = i.args[0].kind == 1 && (L(Ref(i, 0)).xmm >= 0 || IsZeroVec(Ref(i, 0)));
        Xmm s = xmm0;
        if (vx) {
            s = ValXmm(Ref(i, 0));
        } else {
            const Reg64 x = ArgGpr(i, 0);
            s = ScratchXmm();
            c.vmovq(s, x);
        }
        const Xmm d = DefXmm(g);
        o == O(Op::VectorBroadcast32) ? c.vpshufd(d, s, 0) : c.vpshufd(d, s, 0x44);
        break;
    }
    case Op::VectorBroadcastElement8: case Op::VectorBroadcastElement16: {
        const bool bytes = o == O(Op::VectorBroadcastElement8);
        const u8 offset = static_cast<u8>(Imm(i, 1) * (bytes ? 1 : 2));
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (offset) c.vpsrldq(d, v, offset);
        bytes ? c.vpbroadcastb(d, offset ? d : v) : c.vpbroadcastw(d, offset ? d : v);
        break;
    }
    case Op::VectorBroadcastElement32: case Op::VectorBroadcastElement64: {
        if (skip_vec_op[Pos(g)]) {
            break;
        }
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorBroadcastElement32)) {
            c.vpshufd(d, v, static_cast<u8>(lane * 0x55));
        } else {
            c.vpshufd(d, v, lane ? 0xEE : 0x44);
        }
        break;
    }
    case Op::VectorBroadcastLower8: case Op::VectorBroadcastLower16: case Op::VectorBroadcastLower32: {
        const bool vx = i.args[0].kind == 1 && (L(Ref(i, 0)).xmm >= 0 || IsZeroVec(Ref(i, 0)));
        Xmm s = xmm0;
        if (vx) {
            s = ValXmm(Ref(i, 0));
        } else {
            const Reg64 x = ArgGpr(i, 0);
            s = ScratchXmm();
            c.vmovd(s, x.cvt32());
        }
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorBroadcastLower8)) {
            c.vpbroadcastb(d, s);
        } else if (o == O(Op::VectorBroadcastLower16)) {
            c.vpbroadcastw(d, s);
        } else {
            c.vpshufd(d, s, 0);
        }
        c.vmovq(d, d);
        break;
    }
    case Op::VectorBroadcastElementLower8: case Op::VectorBroadcastElementLower16: case Op::VectorBroadcastElementLower32: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorBroadcastElementLower32)) {
            c.vpshufd(d, v, static_cast<u8>(lane * 0x55));
        } else if (o == O(Op::VectorBroadcastElementLower16)) {
            const Reg64 t = ScratchGpr();
            c.vpextrw(t.cvt32(), v, lane);
            c.vmovd(d, t.cvt32());
            c.vpbroadcastw(d, d);
        } else {
            const Reg64 t = ScratchGpr();
            c.vpextrb(t.cvt32(), v, lane);
            c.vmovd(d, t.cvt32());
            c.vpbroadcastb(d, d);
        }
        c.vmovq(d, d);
        break;
    }
    case Op::VectorInterleaveLower8: case Op::VectorInterleaveLower16: case Op::VectorInterleaveLower32: case Op::VectorInterleaveLower64:
    case Op::VectorInterleaveUpper8: case Op::VectorInterleaveUpper16: case Op::VectorInterleaveUpper32: case Op::VectorInterleaveUpper64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorInterleaveLower8: c.vpunpcklbw(d, a, b); break;
        case Op::VectorInterleaveLower16: c.vpunpcklwd(d, a, b); break;
        case Op::VectorInterleaveLower32: c.vpunpckldq(d, a, b); break;
        case Op::VectorInterleaveLower64: c.vpunpcklqdq(d, a, b); break;
        case Op::VectorInterleaveUpper8: c.vpunpckhbw(d, a, b); break;
        case Op::VectorInterleaveUpper16: c.vpunpckhwd(d, a, b); break;
        case Op::VectorInterleaveUpper32: c.vpunpckhdq(d, a, b); break;
        default: c.vpunpckhqdq(d, a, b); break;
        }
        break;
    }
    case Op::VectorExtract: case Op::VectorExtractLower: {
        const u8 pos = static_cast<u8>(Imm(i, 2) / 8);  // the IR position is in bits
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorExtract)) {
            c.vpalignr(d, b, a, pos);
        } else {
            const Xmm t = ScratchXmm();
            c.vpunpcklqdq(t, a, b);
            c.vpsrldq(d, t, pos);
            c.vmovq(d, d);
        }
        break;
    }
    case Op::VectorNot: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpcmpeqd(t, t, t);
        c.vpxor(d, a, t);
        break;
    }
    case Op::VectorRotateWholeVectorRight: {
        const u8 shift = static_cast<u8>(Imm(i, 1) / 8);  // the IR amount is in bits
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vpalignr(d, a, a, shift);
        break;
    }
    case Op::VectorReverseElementsInLongGroups32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vpshufd(d, a, 0xB1);
        break;
    }
    case Op::VectorDeinterleaveEven32: case Op::VectorDeinterleaveOdd32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        c.vshufps(d, a, b, o == O(Op::VectorDeinterleaveEven32) ? 0x88 : 0xDD);
        break;
    }
    case Op::VectorMinS8: case Op::VectorMaxS8: case Op::VectorMinU8: case Op::VectorMaxU8:
    case Op::VectorMinS16: case Op::VectorMaxS16: case Op::VectorMinU16: case Op::VectorMaxU16:
    case Op::VectorMinS32: case Op::VectorMaxS32: case Op::VectorMinU32: case Op::VectorMaxU32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorMinS8: c.vpminsb(d, a, b); break;
        case Op::VectorMaxS8: c.vpmaxsb(d, a, b); break;
        case Op::VectorMinU8: c.vpminub(d, a, b); break;
        case Op::VectorMaxU8: c.vpmaxub(d, a, b); break;
        case Op::VectorMinS16: c.vpminsw(d, a, b); break;
        case Op::VectorMaxS16: c.vpmaxsw(d, a, b); break;
        case Op::VectorMinU16: c.vpminuw(d, a, b); break;
        case Op::VectorMaxU16: c.vpmaxuw(d, a, b); break;
        case Op::VectorMinS32: c.vpminsd(d, a, b); break;
        case Op::VectorMaxS32: c.vpmaxsd(d, a, b); break;
        case Op::VectorMinU32: c.vpminud(d, a, b); break;
        default: c.vpmaxud(d, a, b); break;
        }
        break;
    }
    case Op::FPVectorEqual32: case Op::FPVectorEqual64:
    case Op::FPVectorGreater32: case Op::FPVectorGreater64:
    case Op::FPVectorGreaterEqual32: case Op::FPVectorGreaterEqual64: {
        const bool is_64 = o == O(Op::FPVectorEqual64) || o == O(Op::FPVectorGreater64) || o == O(Op::FPVectorGreaterEqual64);
        const u8 pred = (o == O(Op::FPVectorEqual32) || o == O(Op::FPVectorEqual64)) ? 0x00
                      : (o == O(Op::FPVectorGreater32) || o == O(Op::FPVectorGreater64)) ? 0x0E : 0x0D;
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        is_64 ? c.vcmppd(d, a, b, pred) : c.vcmpps(d, a, b, pred);
        break;
    }
    case Op::FPVectorPairedAdd32: case Op::FPVectorPairedAdd64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm ev = ScratchXmm();
        const Xmm od = ScratchXmm();
        const Xmm d = DefXmm(g);
        const bool wide = o == O(Op::FPVectorPairedAdd64);
        if (wide) {
            c.vunpcklpd(ev, a, b);
            c.vunpckhpd(od, a, b);
            c.vaddpd(d, ev, od);
        } else {
            c.vshufps(ev, a, b, 0x88);
            c.vshufps(od, a, b, 0xDD);
            c.vaddps(d, ev, od);
        }
        if (!opts.fast_nan) NanFixVectorRegs(d, wide, {ev.getIdx(), od.getIdx()});
        break;
    }
    case Op::FPVectorPairedAddLower32: {
        // result = {a0 + a1, b0 + b1, 0, 0}
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm ev = ScratchXmm();
        const Xmm od = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vunpcklpd(ev, a, b);           // a0 a1 b0 b1
        c.vshufps(od, ev, ev, 0xDD);     // a1 b1 a1 b1
        c.vshufps(ev, ev, ev, 0x88);     // a0 b0 a0 b0
        c.vaddps(d, ev, od);
        if (!opts.fast_nan) {
            NanFixVectorRegs(d, false, {ev.getIdx(), od.getIdx()});
        }
        c.vmovq(d, d);
        break;
    }
    case Op::FPVectorDiv32: case Op::FPVectorDiv64: {
        const bool wide = o == O(Op::FPVectorDiv64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        wide ? c.vdivpd(d, a, b) : c.vdivps(d, a, b);
        if (!opts.fast_nan) {
            NanFixVectorRegs(d, wide, {a.getIdx(), b.getIdx()});
        }
        break;
    }
    case Op::FPVectorSqrt32: case Op::FPVectorSqrt64: {
        const bool wide = o == O(Op::FPVectorSqrt64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        wide ? c.vsqrtpd(d, a) : c.vsqrtps(d, a);
        if (!opts.fast_nan) {
            NanFixVectorRegs(d, wide, {a.getIdx()});
        }
        break;
    }
    case Op::FPVectorRSqrtEstimate32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        Label cold, back;
        c.jmp(cold, CodeGenerator::T_NEAR);
        c.L(back);
        FpCold(cold, back, {a.getIdx()}, d.getIdx(), 0, FpHelper::Info(FpHelper::kRSqrtEst, 32, false));
        break;
    }
    case Op::FPVectorToSignedFixed32: case Op::FPVectorToUnsignedFixed32: {
        // Inline cvttps2dq; lanes it cannot convert exactly (NaN, out of range, negative for
        // unsigned, exactly INT32_MIN) send the whole vector to the helper
        const bool is_u = o == O(Op::FPVectorToUnsignedFixed32);
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const u32 rounding = static_cast<u32>(Imm(i, 2));
        const Xmm x0 = ArgXmm(i, 0);
        const Xmm x = ScratchXmm();
        const Xmm d = DefXmm(g);
        Label cold, back;
        if (rounding > 3) {
            c.jmp(cold, CodeGenerator::T_NEAR);
        } else {
            c.vmovaps(x, x0);
            if (fbits != 0) {
                const float sc = std::ldexp(1.0f, static_cast<int>(fbits));
                u32 bits;
                std::memcpy(&bits, &sc, 4);
                const Reg64 t = ScratchGpr();
                const Xmm k = ScratchXmm();
                c.mov(t.cvt32(), bits);
                c.vmovd(k, t.cvt32());
                c.vpshufd(k, k, 0);
                c.vmulps(x, x, k);
            }
            if (rounding != 3) {
                static const u8 mode[3] = {0, 2, 1};
                c.vroundps(x, x, mode[rounding]);
            }
            c.vcvttps2dq(d, x);
            if (is_u) {
                const Reg64 t = ScratchGpr();
                c.vmovmskps(t.cvt32(), d);  // a sign bit: negative, NaN or >= 2^31
                c.test(t.cvt32(), t.cvt32());
                c.jnz(cold, CodeGenerator::T_NEAR);
            } else {
                const Xmm k = ScratchXmm();
                c.vpcmpeqd(k, k, k);
                c.vpslld(k, k, 31);  // 0x80000000 per lane
                c.vpcmpeqd(k, k, d);
                c.vptest(k, k);
                c.jnz(cold, CodeGenerator::T_NEAR);
            }
        }
        c.L(back);
        FpCold(cold, back, {x0.getIdx()}, d.getIdx(), 0,
               FpHelper::Info(FpHelper::kToFixed, 32, false) | (u64{fbits} << FpHelper::kFbitsShift) |
                   (u64{rounding} << FpHelper::kRoundShift) | (is_u ? FpHelper::kUnsigned : 0));
        break;
    }
    case Op::VectorReduceAdd32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        c.vphaddd(t, a, a);
        c.vphaddd(t, t, t);
        const Reg64 d = DefGpr(g);
        c.vmovd(d.cvt32(), t);
        break;
    }
    case Op::VectorSignExtend8: case Op::VectorSignExtend16: case Op::VectorSignExtend32: {
        const auto a = ArgXmm(i, 0);
        const auto d = DefXmm(g);
        if (o == O(Op::VectorSignExtend8)) c.vpmovsxbw(d, a);
        else if (o == O(Op::VectorSignExtend16)) c.vpmovsxwd(d, a);
        else c.vpmovsxdq(d, a);
        break;
    }
    case Op::VectorCountLeadingZeros32: {
        static const Xbyak::util::Cpu cpu;
        if (!cpu.has(Xbyak::util::Cpu::tLZCNT)) return Fail("LZCNT unavailable");
        const auto a = ArgXmm(i, 0);
        const auto d = DefXmm(g);
        const auto tmp = ScratchGpr().cvt32();
        for (int lane = 0; lane < 4; ++lane) {
            c.vpextrd(tmp, a, lane);
            c.lzcnt(tmp, tmp);
            if (!lane) c.vmovd(d, tmp);
            else c.vpinsrd(d, d, tmp, lane);
        }
        break;
    }
    case Op::VectorDeinterleaveEvenLower16: case Op::VectorDeinterleaveOddLower16: {
        const auto a = ArgXmm(i, 0);
        const auto b = ArgXmm(i, 1);
        const auto d = DefXmm(g);
        c.vpunpcklqdq(d, a, b);
        if (o == O(Op::VectorDeinterleaveEvenLower16)) c.vpslld(d, d, 16);
        c.vpsrad(d, d, 16);
        c.vpackssdw(d, d, d);
        c.vmovq(d, d);
        break;
    }
    case Op::VectorPairedAddLower8: case Op::VectorPairedAddLower16: case Op::VectorPairedAddLower32: {
        const auto a = ArgXmm(i, 0);
        const auto b = ArgXmm(i, 1);
        const auto d = DefXmm(g);
        c.vpunpcklqdq(d, a, b);
        if (o == O(Op::VectorPairedAddLower8)) {
            const auto temp = ScratchXmm();
            c.vpsllw(temp, d, 8);
            c.vpaddw(d, d, temp);
            c.vpsrlw(d, d, 8);
            c.vpxor(temp, temp, temp);
            c.vpackuswb(d, d, temp);
        } else {
            if (o == O(Op::VectorPairedAddLower16)) c.vphaddw(d, d, d);
            else c.vphaddd(d, d, d);
            c.vmovq(d, d);
        }
        break;
    }
    case Op::VectorZeroExtend8: case Op::VectorZeroExtend16: case Op::VectorZeroExtend32: case Op::VectorZeroExtend64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorZeroExtend8)) {
            c.vpmovzxbw(d, a);
        } else if (o == O(Op::VectorZeroExtend16)) {
            c.vpmovzxwd(d, a);
        } else if (o == O(Op::VectorZeroExtend32)) {
            c.vpmovzxdq(d, a);
        } else {
            c.vmovq(d, a);
        }
        break;
    }
    case Op::FPVectorFromSignedFixed32: case Op::FPVectorFromUnsignedFixed32: {
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::FPVectorFromSignedFixed32)) {
            c.vcvtdq2ps(d, a);
        } else {
            // Split u32 into lo 16 bits + hi 16 bits -> exact float conversion
            const Xmm lo = ScratchXmm();
            const Xmm hi = ScratchXmm();
            const Xmm scale = ScratchXmm();
            const Reg64 t = ScratchGpr();
            c.vpslld(lo, a, 16);
            c.vpsrld(lo, lo, 16);
            c.vpsrld(hi, a, 16);
            c.vcvtdq2ps(lo, lo);
            c.vcvtdq2ps(hi, hi);
            c.mov(t.cvt32(), 0x47800000u);  // 65536.0f
            c.vmovd(scale, t.cvt32());
            c.vpshufd(scale, scale, 0);
            c.vfmadd231ps(lo, hi, scale);
            c.vmovaps(d, lo);
        }
        if (fbits != 0) {
            const float s = std::ldexp(1.0f, -static_cast<int>(fbits));
            u32 bits;
            std::memcpy(&bits, &s, 4);
            const Reg64 t = ScratchGpr();
            const Xmm k = ScratchXmm();
            c.mov(t.cvt32(), bits);
            c.vmovd(k, t.cvt32());
            c.vpshufd(k, k, 0);
            c.vmulps(d, d, k);
        }
        break;
    }
    case Op::FPVectorRecipStepFused32: case Op::FPVectorRecipStepFused64:
    case Op::FPRecipStepFused32: case Op::FPRecipStepFused64: {
        const bool vec = o == O(Op::FPVectorRecipStepFused32) || o == O(Op::FPVectorRecipStepFused64);
        const bool wide = o == O(Op::FPRecipStepFused64) || o == O(Op::FPVectorRecipStepFused64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        const Reg64 t = ScratchGpr();
        c.mov(t, wide ? 0x4000000000000000ull : 0x40000000ull);
        c.vmovq(d, t);
        Label cold, back;
        if (vec) {
            c.vpshufd(d, d, wide ? 0x44 : 0);
            wide ? c.vfnmadd231pd(d, a, b) : c.vfnmadd231ps(d, a, b);
            const Xmm test = ScratchXmm();
            wide ? c.vcmpunordpd(test, d, d) : c.vcmpunordps(test, d, d);
            c.vptest(test, test);
            c.jnz(cold, CodeGenerator::T_NEAR);
        } else {
            wide ? c.vfnmadd231sd(d, a, b) : c.vfnmadd231ss(d, a, b);
            wide ? c.vucomisd(d, d) : c.vucomiss(d, d);
            c.jp(cold, CodeGenerator::T_NEAR);
        }
        c.L(back);
        FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), vec ? 0 : wide ? 2 : 1,
               FpHelper::Info(FpHelper::kRecipStep, wide ? 64 : 32, !vec));
        if (!vec && !xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPVectorRSqrtStepFused32: case Op::FPRSqrtStepFused32: {
        // (3.0f - a * b) * 0.5f
        const bool is_vec = o == O(Op::FPVectorRSqrtStepFused32);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm half = ScratchXmm();
        const Reg64 t = ScratchGpr();
        const Xmm d = DefXmm(g);
        c.mov(t.cvt32(), 0x40400000u);  // 3.0f
        c.vmovd(d, t.cvt32());
        if (is_vec) c.vpshufd(d, d, 0);
        is_vec ? c.vfnmadd231ps(d, a, b) : c.vfnmadd231ss(d, a, b);
        c.mov(t.cvt32(), 0x3F000000u);  // 0.5f
        c.vmovd(half, t.cvt32());
        if (is_vec) c.vpshufd(half, half, 0);
        is_vec ? c.vmulps(d, d, half) : c.vmulss(d, d, half);
        {
            Label cold, back;
            is_vec ? c.vcmpunordps(half, d, d) : c.vcmpunordss(half, d, d);
            if (is_vec) {
                c.vptest(half, half);
                c.jnz(cold, CodeGenerator::T_NEAR);
            } else {
                c.vmovd(t.cvt32(), half);
                c.test(t.cvt32(), t.cvt32());
                c.jnz(cold, CodeGenerator::T_NEAR);
            }
            c.L(back);
            FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), is_vec ? 0 : 1, FpHelper::Info(FpHelper::kRSqrtStep, 32, !is_vec));
        }
        if (!is_vec && !xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::VectorTable:
        break;
    case Op::VectorTableLookup128: {
        const InstRec& table = I(Ref(i, 1));
        const Xmm indices = ArgXmm(i, 2);
        const Xmm d = DefXmm(g);
        const Xmm bias = ScratchXmm();
        const Xmm idx = ScratchXmm();
        const Xmm part = ScratchXmm();
        const Reg32 t = ScratchGpr().cvt32();
        auto splat = [&](Xmm x, int v) {
            c.mov(t, v);
            c.vmovd(x, t);
            c.vpbroadcastb(x, x);
        };
        // Unsigned saturating +112 leaves the low nibble unchanged and sets
        // PSHUFB's zero bit for every index outside [0,16), including 128..255.
        splat(bias, 0x70);
        int n = 0;
        for (; n < 4 && table.args[n].kind; ++n) {
            const Xmm source = ArgXmm(table, n);
            if (n) {
                splat(idx, n * 16);
                c.vpsubb(idx, indices, idx);
            }
            c.vpaddusb(idx, n ? idx : indices, bias);
            c.vpshufb(n ? part : d, source, idx);
            if (n) c.vpor(d, d, part);
        }
        if (!n) return Fail("empty vector table");
        if (i.args[0].kind != 1 || !IsZeroVec(Ref(i, 0))) {
            splat(bias, 128 - n * 16);
            c.vpaddusb(idx, indices, bias);
            c.vpblendvb(d, d, ArgXmm(i, 0), idx);
        }
        for (const auto& a : table.args) {
            if (a.kind == 1 && last[a.ref - base] == Pos(g) && L(a.ref).defined) FreeValue(a.ref);
        }
        break;
    }
    case Op::VectorSignedSaturatedNarrowToUnsigned16: case Op::VectorSignedSaturatedNarrowToUnsigned32:
    case Op::VectorSignedSaturatedNarrowToSigned16: case Op::VectorSignedSaturatedNarrowToSigned32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm tmp = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpxor(tmp, tmp, tmp);
        // Widen the packed lanes again. Any difference sets the sticky FPSR.QC flag.
        switch (static_cast<Op>(o)) {
        case Op::VectorSignedSaturatedNarrowToUnsigned16: c.vpackuswb(d, a, tmp); c.vpmovzxbw(tmp, d); break;
        case Op::VectorSignedSaturatedNarrowToUnsigned32: c.vpackusdw(d, a, tmp); c.vpmovzxwd(tmp, d); break;
        case Op::VectorSignedSaturatedNarrowToSigned16: c.vpacksswb(d, a, tmp); c.vpmovsxbw(tmp, d); break;
        default: c.vpackssdw(d, a, tmp); c.vpmovsxwd(tmp, d); break;
        }
        c.vpxor(tmp, tmp, a);
        c.vptest(tmp, tmp);
        Label set_qc, back_qc;
        c.jnz(set_qc, CodeGenerator::T_NEAR);
        c.L(back_qc);
        deferred.push_back([this, set_qc, back_qc]() mutable {
            c.L(set_qc);
            c.or_(dword[r15 + 868], 1u << 27);
            c.jmp(back_qc, CodeGenerator::T_NEAR);
        });
        break;
    }
    case Op::VectorNarrow32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpslld(t, a, 16);
        c.vpsrad(t, t, 16);
        c.vpackssdw(d, t, t);
        c.vmovq(d, d);
        break;
    }
    case Op::FPVectorRecipEstimate32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        Label cold, back;
        c.jmp(cold, CodeGenerator::T_NEAR);
        c.L(back);
        FpCold(cold, back, {a.getIdx()}, d.getIdx(), 0, FpHelper::Info(FpHelper::kRecipEst, 32, false));
        break;
    }
    case Op::VectorEqual8: case Op::VectorEqual16: case Op::VectorEqual32: case Op::VectorEqual64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorEqual8: c.vpcmpeqb(d, a, b); break;
        case Op::VectorEqual16: c.vpcmpeqw(d, a, b); break;
        case Op::VectorEqual32: c.vpcmpeqd(d, a, b); break;
        default: c.vpcmpeqq(d, a, b); break;
        }
        break;
    }
    case Op::FPVectorAbs32: case Op::FPVectorAbs64: case Op::FPVectorNeg32: case Op::FPVectorNeg64: {
        const bool is_neg = o == O(Op::FPVectorNeg32) || o == O(Op::FPVectorNeg64);
        const bool is_64 = o == O(Op::FPVectorNeg64) || o == O(Op::FPVectorAbs64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm k = ScratchXmm();
        const Reg64 t = ScratchGpr();
        if (is_64) {
            c.mov(t, is_neg ? 0x8000000000000000ull : 0x7FFFFFFFFFFFFFFFull);
            c.vmovq(k, t);
            c.vpshufd(k, k, 0x44);
        } else {
            c.mov(t.cvt32(), is_neg ? 0x80000000u : 0x7FFFFFFFu);
            c.vmovd(k, t.cvt32());
            c.vpshufd(k, k, 0);
        }
        const Xmm d = DefXmm(g);
        if (is_neg) {
            is_64 ? c.vxorpd(d, a, k) : c.vxorps(d, a, k);
        } else {
            is_64 ? c.vandpd(d, a, k) : c.vandps(d, a, k);
        }
        break;
    }
    case Op::FPVectorMin32: case Op::FPVectorMin64: case Op::FPVectorMax32: case Op::FPVectorMax64:
    case Op::FPVectorMinNumeric32: case Op::FPVectorMinNumeric64: case Op::FPVectorMaxNumeric32: case Op::FPVectorMaxNumeric64: {
        const bool is_64 = o == O(Op::FPVectorMin64) || o == O(Op::FPVectorMax64) ||
                           o == O(Op::FPVectorMinNumeric64) || o == O(Op::FPVectorMaxNumeric64);
        const bool is_max = o == O(Op::FPVectorMax32) || o == O(Op::FPVectorMax64) ||
                            o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64);
        const bool numeric = o == O(Op::FPVectorMinNumeric32) || o == O(Op::FPVectorMinNumeric64) ||
                             o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm eq = ScratchXmm();
        const Xmm z = ScratchXmm();  // before the first jump to cold: an allocation may spill
        const Xmm d = DefXmm(g);
        Label cold, back;
        is_64 ? c.vcmpunordpd(eq, a, b) : c.vcmpunordps(eq, a, b);
        c.vptest(eq, eq);
        c.jnz(cold, CodeGenerator::T_NEAR);  // a NaN lane: helper for every lane
        if (is_max) {
            is_64 ? c.vmaxpd(d, a, b) : c.vmaxps(d, a, b);
        } else {
            is_64 ? c.vminpd(d, a, b) : c.vminps(d, a, b);
        }
        is_64 ? c.vcmpeqpd(eq, a, b) : c.vcmpeqps(eq, a, b);
        is_max ? c.vandps(z, a, b) : c.vorps(z, a, b);
        c.vblendvps(d, d, z, eq);
        if (is_64) {
            c.vpcmpeqq(z, z, z);
            c.vpsrlq(z, z, 54);
            c.vpsllq(z, z, 52);
            c.vmulpd(d, d, z);
        } else {
            c.vpcmpeqd(z, z, z);
            c.vpsrld(z, z, 25);
            c.vpslld(z, z, 23);
            c.vmulps(d, d, z);
        }
        c.L(back);
        FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), 0,
               FpHelper::Info(static_cast<FpHelper::Op>(is_max ? (numeric ? FpHelper::kMaxNum : FpHelper::kMax)
                                                               : (numeric ? FpHelper::kMinNum : FpHelper::kMin)),
                              is_64 ? 64 : 32, false));
        break;
    }
    case Op::VectorZeroUpper: {
        if (skip_vec_op[Pos(g)]) {
            break;
        }
        if (skip_xmm_zext[Pos(g)]) {
            if (i.args[0].kind == 1) {
                const u32 r0 = Ref(i, 0);
                if (r0 >= base && r0 < base + loc.size() && L(r0).xmm >= 0 && last[r0 - base] > Pos(g) &&
                    last[Pos(g)] <= last[r0 - base]) {
                    Alias(g, L(r0).xmm, true, L(r0).xmm_lane);
                    break;
                }
            }
            DefXmm(g, 0);
            break;
        }
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vmovq(d, v);
        break;
    }
    case Op::AESEncryptSingleRound: case Op::AESDecryptSingleRound:
    case Op::AESMixColumns: case Op::AESInverseMixColumns: {
        static const Xbyak::util::Cpu cpu;
        if (!cpu.has(Xbyak::util::Cpu::tAESNI)) return Fail("AES-NI unavailable");
        const auto d = DefXmm(g, 0);
        if (o == O(Op::AESInverseMixColumns)) {
            c.aesimc(d, d);
        } else {
            const auto zero = ScratchXmm();
            c.vpxor(zero, zero, zero);
            if (o == O(Op::AESEncryptSingleRound)) c.aesenclast(d, zero);
            else {
                c.aesdeclast(d, zero);
                // Cancel InvShiftRows/InvSubBytes, leaving just MixColumns.
                if (o == O(Op::AESMixColumns)) c.aesenc(d, zero);
            }
        }
        break;
    }
    case Op::SHA256Hash: case Op::SHA256MessageSchedule0: case Op::SHA256MessageSchedule1: {
        static const Xbyak::util::Cpu cpu;
        if (!cpu.has(Xbyak::util::Cpu::tSHA)) return Fail("SHA extensions unavailable");
        const auto a = ArgXmm(i, 0);
        const auto b = ArgXmm(i, 1);
        if (o == O(Op::SHA256MessageSchedule0)) {
            const auto d = DefXmm(g, 0);
            c.sha256msg1(d, b);
            break;
        }
        const auto w = ArgXmm(i, 2);
        if (o == O(Op::SHA256MessageSchedule1)) {
            const auto d = DefXmm(g);
            c.vpalignr(d, w, b, 4);
            c.vpaddd(d, a, d);
            c.sha256msg2(d, w);
            break;
        }
        // SHA256RNDS2 consumes XMM0 implicitly. Reserve it for both
        // rounds, preserving a live value even if it is one of the inputs.
        const bool save = xmm_owner[0] != kFree;
        if (!save) xmm_owner[0] = kScratchOwner;
        locked_xmm |= 1;
        const auto saved = ScratchXmm();
        const auto x = ScratchXmm();
        const auto d = DefXmm(g);
        if (save) c.vmovaps(saved, xmm0);
        c.vshufps(x, b, a, 0xBB);
        c.vshufps(d, b, a, 0x11);
        c.vmovaps(xmm0, w);
        c.sha256rnds2(x, d);
        c.vpunpckhqdq(xmm0, xmm0, xmm0);
        c.sha256rnds2(d, x);
        c.vshufps(d, d, x, Imm(i, 3) ? 0xBB : 0x11);
        if (save) c.vmovaps(xmm0, saved);
        break;
    }
    case Op::VectorTranspose32: case Op::VectorTranspose64: {
        const auto a = ArgXmm(i, 0);
        const auto b = ArgXmm(i, 1);
        const auto d = DefXmm(g);
        if (o == O(Op::VectorTranspose32)) {
            c.vshufps(d, a, b, Imm(i, 2) ? 0xDD : 0x88);
            c.vpshufd(d, d, 0xD8);
        } else c.vshufpd(d, a, b, Imm(i, 2) ? 3 : 0);
        break;
    }
    case Op::VectorSignedSaturatedAdd16: {
        const auto a = ArgXmm(i, 0);
        const auto b = ArgXmm(i, 1);
        const auto wrap = ScratchXmm();
        const auto d = DefXmm(g);
        c.vpaddw(wrap, a, b);
        c.vpaddsw(d, a, b);
        c.vpxor(wrap, wrap, d);
        c.vptest(wrap, wrap);
        Label set_qc, back_qc;
        c.jnz(set_qc, CodeGenerator::T_NEAR);
        c.L(back_qc);
        deferred.push_back([this, set_qc, back_qc]() mutable {
            c.L(set_qc);
            c.or_(dword[r15 + 868], 1u << 27);
            c.jmp(back_qc, CodeGenerator::T_NEAR);
        });
        break;
    }
    case Op::VectorReverseBits: {
        static const bool has_gfni = [] {
            Xbyak::util::Cpu cpu;
            return cpu.has(Xbyak::util::Cpu::tGFNI);
        }();
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (has_gfni) {
            const Reg64 bits = ScratchGpr();
            const Xmm mat = ScratchXmm();
            c.mov(bits, 0x8040201008040201ull);
            c.vmovq(mat, bits);
            c.vpbroadcastq(mat, mat);
            c.vgf2p8affineqb(d, a, mat, 0);
        } else {
            const Reg64 bits = ScratchGpr();
            const Xmm lut_lo = ScratchXmm();
            const Xmm lut_hi = ScratchXmm();
            const Xmm mask = ScratchXmm();
            const Xmm hi = ScratchXmm();
            c.mov(bits, 0x0E060A020C040800ull);
            c.vmovq(lut_lo, bits);
            c.mov(bits, 0x0F070B030D050901ull);
            c.vpinsrq(lut_lo, lut_lo, bits, 1);
            c.vpsllw(lut_hi, lut_lo, 4);
            c.mov(bits.cvt32(), 0x0F0F0F0Fu);
            c.vmovd(mask, bits.cvt32());
            c.vpbroadcastd(mask, mask);
            c.vpand(hi, a, mask);
            c.vpshufb(lut_hi, lut_hi, hi);
            c.vpsrld(hi, a, 4);
            c.vpand(hi, hi, mask);
            c.vpshufb(d, lut_lo, hi);
            c.vpor(d, d, lut_hi);
        }
        break;
    }
    case Op::VectorPopulationCount: {
        const auto a = ArgXmm(i, 0);
        const auto table = ScratchXmm();
        const auto mask = ScratchXmm();
        const auto hi = ScratchXmm();
        const auto d = DefXmm(g);
        const auto bits = ScratchGpr();
        c.mov(bits, 0x0302020102010100ull);
        c.vmovq(table, bits);
        c.mov(bits, 0x0403030203020201ull);
        c.vpinsrq(table, table, bits, 1);
        c.mov(bits.cvt32(), 15);
        c.vmovd(mask, bits.cvt32());
        c.vpbroadcastb(mask, mask);
        c.vpsrlw(hi, a, 4);
        c.vpand(d, a, mask);
        c.vpand(hi, hi, mask);
        c.vpshufb(d, table, d);
        c.vpshufb(hi, table, hi);
        c.vpaddb(d, d, hi);
        break;
    }
    case Op::VectorArithmeticVShift32: case Op::VectorLogicalVShift32: {
        // USHL uses only the signed low byte in each lane. AVX2 zeroes
        // out-of-range counts, so the two directions can be combined.
        const Xmm a = ArgXmm(i, 0);
        const Xmm counts = ArgXmm(i, 1);
        const Xmm shift = ScratchXmm();
        const Xmm left = ScratchXmm();
        const Xmm right = ScratchXmm();
        c.vpslld(shift, counts, 24);
        c.vpsrad(shift, shift, 24);
        c.vpsllvd(left, a, shift);
        c.vpxor(right, right, right);
        c.vpsubd(shift, right, shift);
        if (o == O(Op::VectorArithmeticVShift32)) {
            // Arithmetic overshifts sign-fill, so mask out positive counts.
            c.vpsravd(right, a, shift);
            c.vpsrad(shift, shift, 31);
            c.vpandn(right, shift, right);
        } else c.vpsrlvd(right, a, shift);
        const Xmm d = DefXmm(g);
        c.vpor(d, left, right);
        break;
    }
    case Op::VectorMultiply16: case Op::VectorMultiply32:
    case Op::VectorAnd: case Op::VectorOr: case Op::VectorEor: case Op::VectorAdd8: case Op::VectorAdd16: case Op::VectorAdd32:
    case Op::VectorAdd64: case Op::VectorSub8: case Op::VectorSub16: case Op::VectorSub32: case Op::VectorSub64: {
        if (is_zero_vec[Pos(g)]) {
            break;
        }
        if ((o == O(Op::VectorOr) || o == O(Op::VectorAnd)) && i.args[0].kind == 1 && i.args[1].kind == 1 &&
            i.args[0].ref == i.args[1].ref) {
            DefXmm(g, 0);
            break;
        }
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorAnd: c.vpand(d, a, b); break;
        case Op::VectorOr: c.vpor(d, a, b); break;
        case Op::VectorEor: c.vpxor(d, a, b); break;
        case Op::VectorAdd8: c.vpaddb(d, a, b); break;
        case Op::VectorAdd16: c.vpaddw(d, a, b); break;
        case Op::VectorAdd32: c.vpaddd(d, a, b); break;
        case Op::VectorMultiply16: c.vpmullw(d, a, b); break;
        case Op::VectorMultiply32: c.vpmulld(d, a, b); break;
        case Op::VectorAdd64: c.vpaddq(d, a, b); break;
        case Op::VectorSub8: c.vpsubb(d, a, b); break;
        case Op::VectorSub16: c.vpsubw(d, a, b); break;
        case Op::VectorSub32: c.vpsubd(d, a, b); break;
        default: c.vpsubq(d, a, b); break;
        }
        break;
    }
    case Op::VectorAndNot: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);  // ~b & a
        c.vpandn(d, b, a);
        break;
    }
    case Op::VectorLogicalShiftLeft16: case Op::VectorLogicalShiftLeft32: case Op::VectorLogicalShiftLeft64:
    case Op::VectorArithmeticShiftRight16: case Op::VectorArithmeticShiftRight32:
    case Op::VectorLogicalShiftRight16: case Op::VectorLogicalShiftRight32: case Op::VectorLogicalShiftRight64: {
        const u8 s = static_cast<u8>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorLogicalShiftLeft16: c.vpsllw(d, a, s); break;
        case Op::VectorLogicalShiftLeft32: c.vpslld(d, a, s); break;
        case Op::VectorLogicalShiftLeft64: c.vpsllq(d, a, s); break;
        case Op::VectorArithmeticShiftRight16: c.vpsraw(d, a, s); break;
        case Op::VectorArithmeticShiftRight32: c.vpsrad(d, a, s); break;
        case Op::VectorLogicalShiftRight16: c.vpsrlw(d, a, s); break;
        case Op::VectorLogicalShiftRight32: c.vpsrld(d, a, s); break;
        default: c.vpsrlq(d, a, s); break;
        }
        break;
    }
    case Op::FPVectorAdd32: case Op::FPVectorAdd64: case Op::FPVectorSub32: case Op::FPVectorSub64: case Op::FPVectorMul32:
    case Op::FPVectorMul64: case Op::FPVectorMulAdd32: case Op::FPVectorMulAdd64: {
        const bool wide = o == O(Op::FPVectorAdd64) || o == O(Op::FPVectorSub64) || o == O(Op::FPVectorMul64) || o == O(Op::FPVectorMulAdd64);
        const bool three = o == O(Op::FPVectorMulAdd32) || o == O(Op::FPVectorMulAdd64);
        const FpMemFold& mf = fp_mem_fold[Pos(g)];
        const auto can_reuse_xmm = [&](int arg) -> bool {
            if (i.args[arg].kind != 1) return false;
            const u32 v = Ref(i, arg);
            const Loc& l = L(v);
            return l.xmm >= 0 && !l.alias && last[v - base] == Pos(g) && xmm_owner[l.xmm] == static_cast<int>(v);
        };
        if (opts.fast_nan && mf.load_ref != ~0u) {
            const InstRec& li = I(mf.load_ref);
            const auto [va, disp] = MemOperand(li, 16, false);
            const Address mem = Mem(va, 128, disp);
            if (!three) {
                const int other = 1 - mf.arg_idx;
                const Xmm a = ArgXmm(i, other);
                const Xmm d = DefXmm(g);
                switch (static_cast<Op>(o)) {
                case Op::FPVectorAdd32: c.vaddps(d, a, mem); break;
                case Op::FPVectorAdd64: c.vaddpd(d, a, mem); break;
                case Op::FPVectorSub32: c.vsubps(d, a, mem); break;
                case Op::FPVectorSub64: c.vsubpd(d, a, mem); break;
                case Op::FPVectorMul32: c.vmulps(d, a, mem); break;
                default: c.vmulpd(d, a, mem); break;
                }
            } else if (mf.arg_idx == 0) {
                const int r_arg = can_reuse_xmm(1) ? 1 : (can_reuse_xmm(2) ? 2 : 1);
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm oreg = ArgXmm(i, o_arg);
                const Xmm d = DefXmm(g, r_arg);
                wide ? c.vfmadd213pd(d, oreg, mem) : c.vfmadd213ps(d, oreg, mem);
            } else {
                const int o_arg = (mf.arg_idx == 2) ? 1 : 2;
                const Xmm oreg = ArgXmm(i, o_arg);
                const Xmm d = DefXmm(g, 0);
                wide ? c.vfmadd231pd(d, oreg, mem) : c.vfmadd231ps(d, oreg, mem);
            }
            break;
        }
        if (opts.fast_nan && three) {
            if (can_reuse_xmm(0)) {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                const Xmm d = DefXmm(g, 0);
                wide ? c.vfmadd231pd(d, b, cc) : c.vfmadd231ps(d, b, cc);
            } else if (can_reuse_xmm(1) || can_reuse_xmm(2)) {
                const int r_arg = can_reuse_xmm(1) ? 1 : 2;
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm a = ArgXmm(i, 0);
                const Xmm oreg = ArgXmm(i, o_arg);
                const Xmm d = DefXmm(g, r_arg);
                wide ? c.vfmadd213pd(d, oreg, a) : c.vfmadd213ps(d, oreg, a);
            } else {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                const Xmm d = DefXmm(g, 0);
                wide ? c.vfmadd231pd(d, b, cc) : c.vfmadd231ps(d, b, cc);
            }
            break;
        }
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm cc = three ? ArgXmm(i, 2) : b;
        const bool to_pin = direct_pin_q[Pos(g)] >= 0 && !three && opts.fast_nan;
        const Xmm d = to_pin ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);
        if (three) {
            c.vmovaps(d, a);
        }
        switch (static_cast<Op>(o)) {
        case Op::FPVectorAdd32: c.vaddps(d, a, b); break;
        case Op::FPVectorAdd64: c.vaddpd(d, a, b); break;
        case Op::FPVectorSub32: c.vsubps(d, a, b); break;
        case Op::FPVectorSub64: c.vsubpd(d, a, b); break;
        case Op::FPVectorMul32: c.vmulps(d, a, b); break;
        case Op::FPVectorMul64: c.vmulpd(d, a, b); break;
        case Op::FPVectorMulAdd32: c.vfmadd231ps(d, b, cc); break;
        default: c.vfmadd231pd(d, b, cc); break;
        }
        if (to_pin && last[Pos(g)] > Pos(g) + 1) {
            Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
        }
        if (!opts.fast_nan) {
            if (three) NanFixVectorRegs(d, wide, {a.getIdx(), b.getIdx(), cc.getIdx()});
            else NanFixVectorRegs(d, wide, {a.getIdx(), b.getIdx()});
        }
        break;
    }
    default:
        return Fail(std::string("unsupported opcode ") + std::to_string(o));
    }

    // values that die here
    for (int a = 0; a < i.nargs; ++a) {
        if (i.args[a].kind == 1) {
            const u32 v = Ref(i, a);
            if (v >= base && v - base < loc.size() && last[v - base] <= Pos(g) && L(v).defined) {
                FreeValue(v);
            }
        }
    }
    if (i.nargs >= 2 && i.args[1].kind == 1) {
        const u32 v = Ref(i, 1);
        if (v >= base && v < base + addr_fold.size()) {
            const u32 br = addr_fold[v - base].base_ref;
            if (br != ~0u && last[br - base] <= Pos(g) && L(br).defined) {
                FreeValue(br);
            }
        }
    }
    if (fused[Pos(g)]) {
        const u32 opg = static_cast<u32>(fuse_src[Pos(g)]);
        const InstRec& op = I(opg);
        const auto drop = [&](u32 v) {
            if (v >= base && last[v - base] <= Pos(g) && L(v).defined) {
                FreeValue(v);
            }
        };
        if (SrcOf(op) == Src::Logic) {
            drop(opg);
        } else {
            for (int a = 0; a < 2; ++a) {
                if (op.args[a].kind == 1) {
                    drop(Ref(op, a));
                }
            }
        }
    }
    if (ldp_pair[Pos(g)].hx >= 0) {
        const u32 br = ldp_pair[Pos(g)].base_ref;
        if (br >= base && br < base + loc.size() && last[br - base] <= Pos(g) && L(br).defined) {
            FreeValue(br);
        }
    }
    if (stp_pair[Pos(g)].hx >= 0) {
        const u32 br = stp_pair[Pos(g)].base_ref;
        if (br >= base && br < base + loc.size() && last[br - base] <= Pos(g) && L(br).defined) {
            FreeValue(br);
        }
    }
    if (vec_elem_fold[Pos(g)].vec_ref != ~0u) {
        const u32 vr = vec_elem_fold[Pos(g)].vec_ref;
        if (last[vr - base] <= Pos(g) && L(vr).defined) {
            FreeValue(vr);
        }
    }
    if (L(g).defined && last[Pos(g)] <= Pos(g)) {
        FreeValue(g);
    }
    for (u32 p : pseudo_of[Pos(g)]) {
        if (last[p - base] <= Pos(g) && L(p).defined) {
            FreeValue(p);
        }
    }
    if (fp_mem_fold[Pos(g)].load_ref != ~0u) {
        const InstRec& li = I(fp_mem_fold[Pos(g)].load_ref);
        if (li.args[1].kind == 1 && li.args[1].ref >= base && li.args[1].ref < base + loc.size()) {
            const u32 aref = li.args[1].ref;
            const u32 bref = addr_fold[aref - base].base_ref != ~0u ? addr_fold[aref - base].base_ref : aref;
            if (bref >= base && bref < base + loc.size() && last[bref - base] <= Pos(g) && L(bref).defined) {
                FreeValue(bref);
            }
        }
    }
    if (page_base_reg >= 0 && Pos(g) >= page_base_last) {
        gpr_owner[page_base_reg] = kFree;
        page_base_reg = -1;
    }
    FreeScratch();
    return error.empty();
}

void OwnCompiler::JumpTo(u64 pc, size_t bi) {
    const int t = BlockIndex(pc);
    if (t < 0) {
        Fail("missing block");
        return;
    }
    if (static_cast<size_t>(t) != bi + 1) {
        c.jmp(labels[t], JType(labels[t]));
    }
}

void OwnCompiler::AfterCall(const BlockRec& b, size_t bi) {
    // Callee returns target PC in rax (0 on abnormal exit). One compare checks both exit and return PC.
    if (b.end_pc <= 0xFFFFFFFFull) {
        c.mov(ecx, static_cast<u32>(b.end_pc));
    } else {
        c.mov(rcx, b.end_pc);
    }
    c.cmp(rax, rcx);
    Label slow;
    c.jne(slow, CodeGenerator::T_NEAR);
    deferred.push_back([this, slow]() mutable {
        c.L(slow);
        c.test(rax, rax);
        c.jz(epi_raw, CodeGenerator::T_NEAR);
        c.mov(qword[r15 + kStPC], rax);
        SetExit(AotExitReturnMismatch);
        c.xor_(eax, eax);
        c.jmp(epi_raw, CodeGenerator::T_NEAR);
    });
    const int successor = block_of_pc_index[bi * 2];
    if (!host_entry && successor >= 0) {
        const auto& next = fn.blocks[successor];
        if (!next.num_insts && next.kind == static_cast<u32>(BlockKind::TailCall) &&
            next.pc == b.end_pc && next.call_target == next.pc) {
            // Callers already flushed their pins. Transfer directly using
            // the callee's post-return state, including global guest pins.
            c.mov(rax, qword[rip + kSlotDispPlaceholder]);
            RecordSlotReloc(next.call_slot);
            tail_patches.push_back(c.getSize());
            c.jmp(tail_epi, CodeGenerator::T_NEAR);
            return;
        }
    }
    if (HasLocalPins()) ReloadLocalPins(successor);
    JumpTo(b.succ[0], bi);
}

// O(1) inline flat PC-indexed lookup (4-byte arena-relative offset, zero shift/scale).
// Preserves `pc` on miss so slow fallback can probe the hash table or call LookupCallback.
void EmitFlatProbe(CodeGenerator& c, Reg64 pc, Reg64 out_host, Reg64 tmp, Label& miss) {
    c.mov(out_host, pc);
    c.sub(out_host, qword[r15 + kStFlatLo]);
    c.cmp(out_host, qword[r15 + kStFlatSpan]);
    c.jae(miss, CodeGenerator::T_NEAR);
    c.test(out_host.cvt8(), 3);
    c.jnz(miss, CodeGenerator::T_NEAR);
    c.mov(tmp, qword[r15 + kStFlatDisp]);
    c.mov(out_host.cvt32(), dword[tmp + out_host]);
    c.test(out_host.cvt32(), out_host.cvt32());
    c.jz(miss, CodeGenerator::T_NEAR);
    c.add(out_host, qword[r15 + kStArenaBase]);
}

// One acquire load (ordinary MOV on x86) gives a coherent immutable PC/host pair.
// A collision or concurrent invalidation always has a slow path.
void EmitTargetProbe(CodeGenerator& c, Reg64 pc, Reg64 descriptor, Reg64 index, Label& miss) {
    constexpr auto mask = static_cast<u32>((AotDispatchTable::kFastCount - 1) << 2);
    static_assert(sizeof(std::atomic<const AotDispatchTable::Target*>) == 8);
    c.mov(descriptor, qword[r15 + offsetof(AotGuestState, fast_table)]);
    c.mov(index.cvt32(), pc.cvt32());
    c.and_(index.cvt32(), mask);
    c.mov(descriptor, qword[descriptor + index * 2]);
    Label check, hit;
    c.L(check);
    c.test(descriptor, descriptor);
    c.jz(miss, CodeGenerator::T_NEAR);
    c.cmp(qword[descriptor + offsetof(AotDispatchTable::Target, pc)], pc);
    c.je(hit);
    // Acquire on x86. Walk the same chain as AotDispatchTable::Find
    // without saving pins or leaving the current native call stack.
    c.mov(descriptor, qword[descriptor + offsetof(AotDispatchTable::Target, next)]);
    c.jmp(check);
    c.L(hit);
}

void OwnCompiler::Terminal(size_t bi) {
    const BlockRec& b = fn.blocks[bi];
    locked_gpr = locked_xmm = 0;
    const auto target = [&]() -> Reg64 {
        const InstRec& t = I(b.term_value);
        return ArgGpr(t, 0);
    };
    switch (static_cast<BlockKind>(b.kind)) {
    case BlockKind::Jump:
        JumpTo(b.succ[0], bi);
        break;
    case BlockKind::Cond: {
        const bool f = fuse_term_src >= 0;
        CC cc;
        if (term_flags_live) {
            // Host RFLAGS are already live from the inplace Add/Sub at the end of the block!
            cc = FusedCC(SrcOf(I(static_cast<u32>(fuse_term_src))), b.cond);
        } else if (f) {
            fuse_src.push_back(fuse_term_src);  // position n
            cc = CondFor(base + b.num_insts, b.cond, true);
        } else {
            cc = PackedCond(b.cond);
        }
        const int t0 = BlockIndex(b.succ[0]);
        const int t1 = BlockIndex(b.succ[1]);
        if (t0 < 0 || t1 < 0) {
            Fail("missing block");
            return;
        }
        if (cc == kAlways) {
            if (sink_term_nzcv && sink_live0) {  // the sunk NZCV is still owed to the taken successor
                const Src s = SrcOf(I(static_cast<u32>(fuse_term_src)));
                PackFlags(nullptr, s == Src::Sub, s == Src::Logic, true);
            }
            JumpTo(b.succ[0], bi);
        } else if (sink_term_nzcv) {
            const Src s = SrcOf(I(static_cast<u32>(fuse_term_src)));
            const bool is_sub = s == Src::Sub;
            const bool is_logic = s == Src::Logic;
            if (poll_only[t0] || poll_only[t1]) {
                // The header only needs NZCV if it is interrupted. Test
                // the halt flag on the incoming edge without destroying
                // RFLAGS, and enter directly after the poll on success.
                const bool taken = poll_only[t0];
                const int loop = taken ? t0 : t1;
                const int other = taken ? t1 : t0;
                const bool other_live = taken ? sink_live1 : sink_live0;
                Label exit, interrupted;
                Jcc(taken ? CC(cc ^ 1) : cc, other_live ? exit : labels[other]);
                c.mov(ecx, dword[r15 + kStHalt]);
                const auto* body = after_poll[loop].getAddress();
                if (body && c.getCurr() - body <= 120) {
                    c.jrcxz(after_poll[loop]);
                    c.jmp(interrupted, CodeGenerator::T_NEAR);
                } else {
                    Label resume;
                    c.jrcxz(resume);
                    c.jmp(interrupted, CodeGenerator::T_NEAR);
                    c.L(resume);
                    c.jmp(after_poll[loop], JType(after_poll[loop]));
                }
                deferred.push_back([this, interrupted, loop, is_sub, is_logic]() mutable {
                    c.L(interrupted);
                    PackFlags(nullptr, is_sub, is_logic, true);
                    c.jmp(labels[loop], JType(labels[loop]));
                });
                if (other_live) {
                    c.L(exit);
                    PackFlags(nullptr, is_sub, is_logic, true);
                    JumpTo(b.succ[taken ? 1 : 0], bi);
                }
            } else if (sink_live0 && sink_live1) {
                // Both successors need NZCV: capture condition in cl before packing flags once (no duplicate cmp)
                Setcc(cc, cl);
                PackFlags(nullptr, is_sub, is_logic, true);
                c.test(cl, cl);
                if (static_cast<size_t>(t0) == bi + 1) {
                    c.jz(labels[t1], JType(labels[t1]));
                } else {
                    c.jnz(labels[t0], JType(labels[t0]));
                    JumpTo(b.succ[1], bi);
                }
            } else if (!sink_live0 && sink_live1) {
                Jcc(cc, labels[t0]);
                PackFlags(nullptr, is_sub, is_logic, true);
                JumpTo(b.succ[1], bi);
            } else {
                // sink_live0 && !sink_live1
                if (static_cast<size_t>(t1) == bi + 1) {
                    Label edge0;
                    Jcc(cc, edge0);
                    deferred.push_back([this, edge0, t0, is_sub, is_logic]() mutable {
                        c.L(edge0);
                        PackFlags(nullptr, is_sub, is_logic, true);
                        c.jmp(labels[t0], JType(labels[t0]));
                    });
                } else {
                    Jcc(CC(cc ^ 1), labels[t1]);
                    PackFlags(nullptr, is_sub, is_logic, true);
                    JumpTo(b.succ[0], bi);
                }
            }
        } else if (static_cast<size_t>(t0) == bi + 1) {
            Jcc(CC(cc ^ 1), labels[t1]);
        } else {
            Jcc(cc, labels[t0]);
            JumpTo(b.succ[1], bi);
        }
        break;
    }
    case BlockKind::CheckBit: {
        const int t0 = BlockIndex(b.succ[0]);
        const int t1 = BlockIndex(b.succ[1]);
        if (t0 < 0 || t1 < 0) {
            Fail("missing block");
            return;
        }
        const bool fall_t0 = static_cast<size_t>(t0) == bi + 1;
        if (checkbit_fused >= 0) {
            const InstRec& ci = I(static_cast<u32>(checkbit_fused));
            const u16 co = ci.opcode;
            if (IsImm(ci, 0)) {
                const u64 val = Imm(ci, 0);
                const bool taken = co == O(Op::IsZero32) ? (static_cast<u32>(val) == 0)
                                 : co == O(Op::IsZero64) ? (val == 0)
                                                         : (((val >> (Imm(ci, 1) & 63)) & 1) != 0);
                JumpTo(taken ? b.succ[0] : b.succ[1], bi);
                break;
            }
            if (checkbit_mem_gpr >= 0) {
                const int off = GprOffset(checkbit_mem_gpr);
                if (co == O(Op::IsZero32) || co == O(Op::IsZero64)) {
                    checkbit_mem_wide ? c.cmp(qword[r15 + off], 0) : c.cmp(dword[r15 + off], 0);
                    if (fall_t0) {
                        c.jnz(labels[t1], JType(labels[t1]));
                    } else {
                        c.jz(labels[t0], JType(labels[t0]));
                        JumpTo(b.succ[1], bi);
                    }
                } else {
                    const u32 bit = static_cast<u32>(Imm(ci, 1));
                    if (bit < 32) {
                        c.test(dword[r15 + off], 1u << bit);
                    } else {
                        c.test(dword[r15 + off + 4], 1u << (bit - 32));
                    }
                    if (fall_t0) {
                        c.jz(labels[t1], JType(labels[t1]));
                    } else {
                        c.jnz(labels[t0], JType(labels[t0]));
                        JumpTo(b.succ[1], bi);
                    }
                }
                break;
            }
            const Reg64 x = (checkbit_src_ref != ~0u) ? ValGpr(checkbit_src_ref) : ArgGpr(ci, 0);
            if (co == O(Op::IsZero32) || co == O(Op::IsZero64)) {
                co == O(Op::IsZero64) ? c.test(x, x) : c.test(x.cvt32(), x.cvt32());
                if (fall_t0) {
                    c.jnz(labels[t1], JType(labels[t1]));
                } else {
                    c.jz(labels[t0], JType(labels[t0]));
                    JumpTo(b.succ[1], bi);
                }
            } else {
                const u32 bit = static_cast<u32>(Imm(ci, 1));
                if (bit < 32) {
                    c.test(x.cvt32(), 1u << bit);
                    if (fall_t0) {
                        c.jz(labels[t1], JType(labels[t1]));
                    } else {
                        c.jnz(labels[t0], JType(labels[t0]));
                        JumpTo(b.succ[1], bi);
                    }
                } else {
                    c.bt(x, bit);
                    if (fall_t0) {
                        c.jnc(labels[t1], JType(labels[t1]));
                    } else {
                        c.jc(labels[t0], JType(labels[t0]));
                        JumpTo(b.succ[1], bi);
                    }
                }
            }
        } else {
            const InstRec& tv = I(b.term_value);
            if (IsImm(tv, 0)) {
                JumpTo(Imm(tv, 0) != 0 ? b.succ[0] : b.succ[1], bi);
                break;
            }
            const Reg64 v = target();
            c.test(v.cvt32(), v.cvt32());
            if (fall_t0) {
                c.jz(labels[t1], JType(labels[t1]));
            } else {
                c.jnz(labels[t0], JType(labels[t0]));
                JumpTo(b.succ[1], bi);
            }
        }
        break;
    }
    case BlockKind::Call: {
        if (HasLocalPins()) {
            u32 mask = may_def_out[bi];
            if (VerifiedAbi()) {
                if (const auto it = fn.call_keep.find(b.end_pc); it != fn.call_keep.end()) {
                    const u32 dead_scratch = NxCpu::Aot::AbiScan::kCallDropped.x & ~it->second.x;
                    mask &= ~dead_scratch;
                }
            } else if (opts.aapcs_abi) {
                mask &= ~NxCpu::Aot::AbiScan::kCallDropped.x;
            }
            FlushLocalPins(mask);
        }
        c.call(qword[rip + kSlotDispPlaceholder]);
        RecordSlotReloc(b.call_slot, 0);
        ++call_sites;
        AfterCall(b, bi);
        break;
    }
    case BlockKind::TailCall: {
        if (HasLocalPins()) {
            FlushLocalPins(may_def_out[bi]);
        }
        ++call_sites;
        if (host_entry) {
            c.call(qword[rip + kSlotDispPlaceholder]);
            RecordSlotReloc(b.call_slot, 0);
            c.jmp(epi, CodeGenerator::T_NEAR);
        } else {
            c.mov(rax, qword[rip + kSlotDispPlaceholder]);
            RecordSlotReloc(b.call_slot, 0);
            tail_patches.push_back(c.getSize());
            c.jmp(tail_epi, CodeGenerator::T_NEAR);
        }
        break;
    }
    case BlockKind::CallIndirect: {
        const Reg64 t = target();
        if (t.getIdx() != rdx.getIdx()) {
            c.mov(rdx, t);
        }
        if (b.import_call) {
            // The import's dynamic branch usually hits another module.
            // Reuse the BR miss semantics and keep the hit on the hot path.
            if (HasLocalPins()) FlushLocalPins(may_def_out[bi]);
            Label miss;
            c.cmp(dword[r15 + kStHalt], 0);
            c.jne(miss, CodeGenerator::T_NEAR);
            EmitTargetProbe(c, rdx, rax, rcx, miss);
            c.call(qword[rax + offsetof(AotDispatchTable::Target, host)]);
            ++call_sites;
            AfterCall(b, bi);
            deferred.push_back([this, miss]() mutable {
                c.L(miss);
                c.mov(qword[r15 + kStPC], rdx);
                SetExit(AotExitIndirect);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
            break;
        }
        const bool self_no_flush = use_self_entry;
        if (self_no_flush) {
            if (fn.entry <= 0xFFFFFFFFull) {
                c.mov(eax, static_cast<u32>(fn.entry));
            } else {
                c.mov(rax, fn.entry);
            }
            Label non_self, after_self;
            c.cmp(rdx, rax);
            c.jne(non_self, CodeGenerator::T_NEAR);
            c.call(fn_self_entry);
            c.L(after_self);
            ++call_sites;
            const int succ_bi = block_of_pc_index[bi * 2 + 0];
            deferred.push_back([this, non_self, after_self, succ_bi]() mutable {
                c.L(non_self);
                FlushLocalPins();
                Label slow_probe, miss, do_call;
                EmitFlatProbe(c, rdx, rax, rcx, slow_probe);
                c.L(do_call);
                c.call(rax);
                ReloadLocalPins(succ_bi);
                c.jmp(after_self, CodeGenerator::T_NEAR);
                c.L(slow_probe);
                EmitTargetProbe(c, rdx, rax, rcx, miss);
                c.mov(rax, qword[rax + offsetof(AotDispatchTable::Target, host)]);
                c.jmp(do_call, CodeGenerator::T_NEAR);
                c.L(miss);
                const int cs = ColdSub();
                c.sub(rsp, cs);
                c.mov(qword[rsp + kScratch], rdx);
                c.mov(qword[rsp + kGprSave + 0], r8);
                c.mov(qword[rsp + kGprSave + 8], r9);
                if (PinX8()) c.mov(qword[rsp + kGprSave + 16], r11);
                c.mov(rcx, r15);
                c.call(qword[r15 + kStLookup]);
                c.mov(r8, qword[rsp + kGprSave + 0]);
                c.mov(r9, qword[rsp + kGprSave + 8]);
                if (PinX8()) c.mov(r11, qword[rsp + kGprSave + 16]);
                c.mov(rdx, qword[rsp + kScratch]);
                c.add(rsp, cs);
                Label missing;
                c.test(rax, rax);
                c.jz(missing, CodeGenerator::T_NEAR);
                c.jmp(do_call, CodeGenerator::T_NEAR);
                c.L(missing);
                c.mov(qword[r15 + kStPC], rdx);
                SetExit(AotExitIndirect);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
            // Local pins already preserved across self-call (and reloaded on non_self path).
            if (b.end_pc <= 0xFFFFFFFFull) {
                c.mov(ecx, static_cast<u32>(b.end_pc));
            } else {
                c.mov(rcx, b.end_pc);
            }
            c.cmp(rax, rcx);
            Label slow;
            c.jne(slow, CodeGenerator::T_NEAR);
            deferred.push_back([this, slow]() mutable {
                c.L(slow);
                c.test(rax, rax);
                c.jz(epi_raw, CodeGenerator::T_NEAR);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitReturnMismatch);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
            JumpTo(b.succ[0], bi);
            break;
        }
        // Hot path inline: compact 2 MiB hash-table probe -> direct call without jumping to cold tail.
        if (HasLocalPins()) {
            FlushLocalPins(CallLiveness() ? may_def_out[bi] : ~0u);
        }
        Label miss, do_call;
        EmitTargetProbe(c, rdx, rax, rcx, miss);
        c.mov(rax, qword[rax + offsetof(AotDispatchTable::Target, host)]);
        c.L(do_call);
        c.call(rax);
        ++call_sites;
        deferred.push_back([this, miss, do_call]() mutable {
            c.L(miss);
            const int cs = ColdSub();
            c.sub(rsp, cs);
            c.mov(qword[rsp + kScratch], rdx);
            c.mov(qword[rsp + kGprSave + 0], r8);
            c.mov(qword[rsp + kGprSave + 8], r9);
            if (PinX8()) c.mov(qword[rsp + kGprSave + 16], r11);
            c.mov(rcx, r15);
            // rdx already holds guest target PC
            c.call(qword[r15 + kStLookup]);
            c.mov(r8, qword[rsp + kGprSave + 0]);
            c.mov(r9, qword[rsp + kGprSave + 8]);
            if (PinX8()) c.mov(r11, qword[rsp + kGprSave + 16]);
            c.mov(rdx, qword[rsp + kScratch]);
            c.add(rsp, cs);
            Label missing;
            c.test(rax, rax);
            c.jz(missing, CodeGenerator::T_NEAR);
            c.jmp(do_call, CodeGenerator::T_NEAR);
            c.L(missing);
            c.mov(qword[r15 + kStPC], rdx);
            SetExit(AotExitIndirect);
            c.xor_(eax, eax);
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        });
        AfterCall(b, bi);
        break;
    }
    case BlockKind::Return: {
        const Reg64 t = target();
        if (t.getIdx() != rax.getIdx()) {
            c.mov(rax, t);
        }
        const bool inline_small_epi = !host_entry && wt_map_borrowed_global < 0 &&
                                      (local_gpr_pins.size() + xmm_gpr_pins.size() <= 2);
        if (!host_entry && (!HasLocalPins() || per_exit_flush || inline_small_epi)) {
            if (HasLocalPins()) {
                u32 mask = may_def_out[bi];
                if (VerifiedAbi()) {
                    mask &= ~(NxCpu::Aot::AbiScan::kRetDropped.x & ~fn.ret_keep.x);
                } else if (opts.aapcs_abi) {
                    mask &= ~NxCpu::Aot::AbiScan::kRetDropped.x;
                }
                FlushLocalPins(mask);
            }
            return_patches.push_back(c.getSize());
            c.add(rsp, 0x12345678);  // patched to `add rsp, frame` (or `ret` when zero_frame)
            c.ret();
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        break;
    }
    case BlockKind::IndirectJump: {
        const Reg64 t = target();
        bool target_in_rdx = false;
        if (auto it = fn.indirect_targets.find(b.end_pc); it != fn.indirect_targets.end() && !it->second.empty()) {
            std::vector<std::pair<u64, int>> entries;
            entries.reserve(it->second.size());
            for (u64 tgt : it->second) {
                const int dst_bi = BlockIndex(tgt);
                if (dst_bi >= 0) entries.emplace_back(tgt, dst_bi);
            }
            if (!entries.empty()) {
                if (t.getIdx() != rdx.getIdx()) c.mov(rdx, t);
                target_in_rdx = true;
                const auto emit_cmp = [&](u64 tgt) {
                    if (tgt <= 0x7FFFFFFFull) {
                        c.cmp(rdx, static_cast<u32>(tgt));
                    } else if (tgt <= 0xFFFFFFFFull) {
                        c.mov(eax, static_cast<u32>(tgt));
                        c.cmp(rdx, rax);
                    } else {
                        c.mov(rax, tgt);
                        c.cmp(rdx, rax);
                    }
                };
                const size_t nent = entries.size();
                const u64 min_pc = entries.front().first;
                const u64 max_pc = entries.back().first;
                const u64 span = max_pc - min_pc;
                const u64 nslots = (span >> 2) + 1;
                if (nent <= 3) {
                    for (const auto& [tgt, dst_bi] : entries) {
                        emit_cmp(tgt);
                        c.je(labels[dst_bi], CodeGenerator::T_NEAR);
                    }
                } else if (nslots <= 256 && nslots <= nent * 4) {
                    // O(1) RIP-relative 32-bit PC-offset jump table (PIC, zero relocations).
                    Label jtab, fallback;
                    c.mov(rax, rdx);
                    if (min_pc <= 0x7FFFFFFFull) {
                        c.sub(rax, static_cast<u32>(min_pc));
                    } else {
                        c.mov(rcx, min_pc);
                        c.sub(rax, rcx);
                    }
                    c.cmp(rax, static_cast<u32>(span));
                    c.ja(fallback, CodeGenerator::T_NEAR);
                    c.test(al, 3);
                    c.jnz(fallback, CodeGenerator::T_NEAR);
                    c.lea(rcx, ptr[rip + jtab]);
                    c.movsxd(rax, dword[rcx + rax]);
                    c.add(rax, rcx);
                    c.jmp(rax);
                    c.L(fallback);
                    std::vector<int> slot_bi(static_cast<size_t>(nslots), -1);
                    for (const auto& [tgt, dst_bi] : entries) {
                        slot_bi[static_cast<size_t>((tgt - min_pc) >> 2)] = dst_bi;
                    }
                    deferred.push_back([this, jtab, fallback, slot_bi = std::move(slot_bi)]() mutable {
                        c.align(4);
                        const size_t table_off = c.getSize();
                        c.L(jtab);
                        const size_t fb_off = static_cast<size_t>(fallback.getAddress() - buf_ptr);
                        for (int dbi : slot_bi) {
                            const size_t dst_off = dbi >= 0 ? static_cast<size_t>(labels[dbi].getAddress() - buf_ptr) : fb_off;
                            const s32 rel = static_cast<s32>(static_cast<int64_t>(dst_off) - static_cast<int64_t>(table_off));
                            c.dd(static_cast<u32>(rel));
                        }
                    });
                } else {
                    // Sparse targets: O(log N) binary-search dispatch tree.
                    Label fallback;
                    std::function<void(size_t, size_t)> emit_tree = [&](size_t lo, size_t hi) {
                        const size_t cnt = hi - lo;
                        if (cnt <= 3) {
                            for (size_t k = lo; k < hi; ++k) {
                                emit_cmp(entries[k].first);
                                c.je(labels[entries[k].second], CodeGenerator::T_NEAR);
                            }
                            c.jmp(fallback, CodeGenerator::T_NEAR);
                            return;
                        }
                        const size_t mid = lo + cnt / 2;
                        Label left;
                        emit_cmp(entries[mid].first);
                        c.je(labels[entries[mid].second], CodeGenerator::T_NEAR);
                        c.jb(left, CodeGenerator::T_NEAR);
                        emit_tree(mid + 1, hi);
                        c.L(left);
                        emit_tree(lo, mid);
                    };
                    emit_tree(0, nent);
                    c.L(fallback);
                }
            }
        }
        if (!host_entry) {
            // BR also terminates switch blocks and tail calls. Keep the
            // original native return address and discard this guest frame.
            if (!target_in_rdx && t.getIdx() != rdx.getIdx()) c.mov(rdx, t);
            if (HasLocalPins()) FlushLocalPins(may_def_out[bi]);
            Label miss;
            const bool bounded = !opts.run_until_exit || !opts.preempt_check;
            if (bounded) {
                c.cmp(dword[r15 + offsetof(AotGuestState, chain_left)], 1);
                c.jbe(miss, CodeGenerator::T_NEAR);
            }
            c.cmp(dword[r15 + kStHalt], 0);
            c.jne(miss, CodeGenerator::T_NEAR);
            EmitTargetProbe(c, rdx, rax, rcx, miss);
            if (bounded) c.dec(dword[r15 + offsetof(AotGuestState, chain_left)]);
            c.mov(rax, qword[rax + offsetof(AotDispatchTable::Target, host)]);
            tail_patches.push_back(c.getSize());
            c.jmp(tail_epi, CodeGenerator::T_NEAR);
            c.L(miss);
            c.mov(qword[r15 + kStPC], rdx);
            SetExit(AotExitIndirect);
            c.xor_(eax, eax);
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
            break;
        }
        c.mov(qword[r15 + kStPC], target_in_rdx ? rdx : t);
        SetExit(AotExitIndirect);
        c.xor_(eax, eax);
        if (per_exit_flush) {
            FlushLocalPins(CallLiveness() ? may_def_out[bi] : must_def_out[bi]);
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        break;
    }
    default: {
        c.mov(rax, b.pc);
        c.mov(qword[r15 + kStPC], rax);
        SetExit(AotExitUnsupported);
        c.xor_(eax, eax);
        if (per_exit_flush) {
            FlushLocalPins(CallLiveness() ? may_def_out[bi] : must_def_out[bi]);
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        break;
    }
    }
    FreeScratch();
}

bool OwnCompiler::HleMemcpyEligible() {
    if (host_entry || !opts.hle_mem || has_calls || fn.blocks.empty()) {
        return false;
    }
    // General structural IR signature for pure leaf memcpy(dst=X0, src=X1, len=X2) -> X0:
    // 1. Only Jump/Cond/CheckBit/Return blocks; no syscalls/barriers/FP/SIMD; SP, X0, X19..X30 untouched.
    // 2. Unpinned live-in at entry is empty (or X30 only); X0, X1, X2 are read.
    // 3. Contains a bulk copy loop (>= 4 64/128-bit loads & stores and Sub64 by >= 32).
    // 4. Every memory write stores data that originates exclusively from a memory read (pure copy).
    if (gpr_live_in.empty() || (gpr_live_in[0] & ~(1u << 30)) != 0) {
        return false;
    }
    const auto is_read_op = [](u16 op) {
        return op == O(Op::A64ReadMemory8) || op == O(Op::A64ReadMemory16) || op == O(Op::A64ReadMemory32) ||
               op == O(Op::A64ReadMemory64) || op == O(Op::A64ReadMemory128);
    };
    const auto is_write_op = [](u16 op) {
        return op == O(Op::A64WriteMemory8) || op == O(Op::A64WriteMemory16) || op == O(Op::A64WriteMemory32) ||
               op == O(Op::A64WriteMemory64) || op == O(Op::A64WriteMemory128);
    };

    u32 stored_gprs = 0;
    u32 load_written_gprs = 0;
    u32 read_gprs_mask = 0;
    int total_loads64 = 0, total_stores64 = 0;
    bool has_bulk_step = false;
    bool has_any_loop = false;
    for (bool h : is_loop_header) {
        if (h) has_any_loop = true;
    }
    if (!has_any_loop) return false;
    for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
        const BlockRec& b = fn.blocks[bi];
        const auto bk = static_cast<BlockKind>(b.kind);
        if (bk != BlockKind::Jump && bk != BlockKind::Cond && bk != BlockKind::CheckBit && bk != BlockKind::Return) {
            return false;
        }
        for (u32 k = 0; k < b.num_insts; ++k) {
            const InstRec& i = fn.insts[b.first_inst + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (o == O(Op::A64CallSupervisor) || o == O(Op::A64ExceptionRaised) ||
                o == O(Op::A64DataMemoryBarrier) || o == O(Op::A64DataSynchronizationBarrier) ||
                o == O(Op::A64SetSP) || GuestQOf(i) >= 0 || (i.type & kU128) || IsFpScalar(o) ||
                o == O(Op::Mul32) || o == O(Op::Mul64) || o == O(Op::Or32) || o == O(Op::Or64) ||
                o == O(Op::Eor32) || o == O(Op::Eor64) || o == O(Op::Not32) || o == O(Op::Not64)) {
                return false;
            }
            const int gg_any = GuestGprOf(i);
            if (gg_any >= 0 && gg_any < 31 && !IsGuestWrite(i)) {
                read_gprs_mask |= 1u << gg_any;
            }
            if (IsGuestWrite(i)) {
                const int gg = GuestGprOf(i);
                if (gg == 0 || gg >= 19) return false;  // X0 return value & callee-saved must stay untouched
                if (gg >= 0) {
                    const int va = o == O(Op::A64SetSP) ? 0 : 1;
                    if (i.args[va].kind == 1 && i.args[va].ref >= b.first_inst && i.args[va].ref < b.first_inst + b.num_insts) {
                        u16 so = fn.insts[i.args[va].ref].opcode;
                        if (so == O(Op::ZeroExtendWordToLong) || so == O(Op::LeastSignificantWord) ||
                            so == O(Op::LeastSignificantHalf) || so == O(Op::LeastSignificantByte)) {
                            const InstRec& si = fn.insts[i.args[va].ref];
                            if (si.args[0].kind == 1 && si.args[0].ref >= b.first_inst && si.args[0].ref < b.first_inst + b.num_insts) {
                                so = fn.insts[si.args[0].ref].opcode;
                            }
                        }
                        if (is_read_op(so)) {
                            load_written_gprs |= 1u << gg;
                        }
                    }
                }
            }
            if (is_read_op(o)) {
                if (o == O(Op::A64ReadMemory64) || o == O(Op::A64ReadMemory128)) ++total_loads64;
            } else if (is_write_op(o)) {
                if (o == O(Op::A64WriteMemory64) || o == O(Op::A64WriteMemory128)) ++total_stores64;
                if (i.args[2].kind != 1 || i.args[2].ref < b.first_inst || i.args[2].ref >= b.first_inst + b.num_insts) {
                    return false;
                }
                u32 vref = i.args[2].ref;
                for (int hop = 0; hop < 3; ++hop) {
                    const InstRec& vi = fn.insts[vref];
                    const u16 vo = vi.opcode;
                    if (vo == O(Op::LeastSignificantByte) || vo == O(Op::LeastSignificantHalf) ||
                        vo == O(Op::LeastSignificantWord) || vo == O(Op::ZeroExtendByteToWord) ||
                        vo == O(Op::ZeroExtendHalfToWord) || vo == O(Op::ZeroExtendWordToLong)) {
                        if (vi.args[0].kind == 1 && vi.args[0].ref >= b.first_inst && vi.args[0].ref < b.first_inst + b.num_insts) {
                            vref = vi.args[0].ref;
                            continue;
                        }
                    }
                    break;
                }
                const InstRec& vi = fn.insts[vref];
                if (is_read_op(vi.opcode)) {
                    // direct load -> store
                } else if (vi.opcode == O(Op::A64GetX) || vi.opcode == O(Op::A64GetW)) {
                    const int gg = GuestGprOf(vi);
                    if (gg < 0 || gg >= 31) return false;
                    stored_gprs |= 1u << gg;
                } else {
                    return false;
                }
            } else if (o == O(Op::Sub64) && i.args[1].kind == 2 && i.args[1].imm >= 32) {
                has_bulk_step = true;
            }
        }
    }
    if ((read_gprs_mask & 7u) != 7u || !has_bulk_step || total_loads64 < 8 || total_stores64 < 8 ||
        (stored_gprs & ~load_written_gprs) != 0) {
        return false;
    }

    // The structure only says "copy loop": run the IR on test copies to know it is memcpy
    return NxCpu::Aot::IrInterp::BehavesAsMemcpy<FunctionIR, BlockKind>(fn);
}

// Skip at most 32 known-continuing iterations per poll. Always run the
// scalar iteration immediately afterwards to define the exact temps,
// flags and control flow. Keep that iteration in the same page as the probe.
void OwnCompiler::EmitByteLoop(ByteLoop loop) {
    const bool reverse = loop == ByteLoop::Reverse;
    const bool wide64 = loop == ByteLoop::Fill64 || loop == ByteLoop::Zero64 || loop == ByteLoop::Copy64;
    const bool copy = reverse || loop == ByteLoop::Copy || loop == ByteLoop::Copy64;
    const bool fill = loop == ByteLoop::Fill || loop == ByteLoop::Fill64 || loop == ByteLoop::Zero64;
    const bool compare = loop == ByteLoop::Compare || loop == ByteLoop::CompareString;
    const bool counted = copy || fill || loop == ByteLoop::Compare;
    const int step = reverse ? -32 : 32;
    const int iters = wide64 ? 4 : 32;
    const int probe_span = wide64 ? 40 : 33;
    Label scalar;
    const auto first = trap_records.size();
    const auto access = [&] {
        if (!opts.fastmem_traps) return;
        NxCpu::Aot::Fault::Site site{};
        site.kind = NxCpu::Aot::Fault::RetryCopy;
        site.host_offset = static_cast<u32>(c.getSize());
        trap_records.push_back(site);
        ++trap_sites;
    };
    if (counted) {
        c.cmp(rsi, iters + 1);
        c.jb(scalar, CodeGenerator::T_NEAR);
    }
    const auto page = [&](const Reg32& temp, const Reg64& pin) {
        c.lea(temp, ptr[pin + (reverse ? -probe_span : 0)]);
        c.and_(temp, 4095);
        c.cmp(temp, 4096 - probe_span);
        c.ja(scalar, CodeGenerator::T_NEAR);
    };
    page(eax, rbx);
    if (copy || compare) page(ecx, rbp);
    if (copy) {
        // Even different guest mappings can alias the same physical page.
        c.sub(eax, ecx);
        if (reverse) c.neg(eax);
        c.dec(eax);
        c.cmp(eax, 31);
        c.jb(scalar, CodeGenerator::T_NEAR);
    }
    c.lea(rcx, ptr[r14 + rbx]);
    if (copy || compare) c.lea(rdx, ptr[r14 + rbp]);
    if (loop == ByteLoop::Fill || loop == ByteLoop::Find) {
        c.vmovd(xmm1, ebp);
        c.vpbroadcastb(ymm1, xmm1);
    } else if (loop == ByteLoop::Fill64) {
        c.vmovq(xmm1, rbp);
        c.vpbroadcastq(ymm1, xmm1);
    } else if (loop == ByteLoop::Zero64) {
        c.vpxor(ymm1, ymm1, ymm1);
    }
    if (copy || fill) {
        if (copy) {
            access();
            c.vmovdqu(ymm1, yword[rdx + (reverse ? -32 : 0)]);
        }
        access();
        c.vmovdqu(yword[rcx + (reverse ? -32 : 0)], ymm1);
        if (!opts.hw_write_track) {
            c.mov(r10, qword[r15 + kStWtMap]);
            WriteTrackWithMap(rbx, reverse ? -1 : 0, r9, r10);
        }
    } else {
        access();
        c.vmovdqu(ymm0, yword[rcx]);
        if (compare) {
            access();
            c.vpcmpeqb(ymm1, ymm0, yword[rdx]);
        }
        if (!counted) {
            c.vpxor(ymm2, ymm2, ymm2);
            c.vpcmpeqb(ymm2, ymm0, ymm2);
            if (loop == ByteLoop::Find) {
                c.vpcmpeqb(ymm1, ymm0, ymm1);
                c.vpor(ymm2, ymm2, ymm1);
            }
            if (compare) c.vpandn(ymm1, ymm2, ymm1); // equal and nonzero
        }
        // The scalar iteration must see the first decisive byte. If W1
        // exceeds 255, a low-byte match merely stops the probe early.
        c.vpmovmskb(eax, compare ? ymm1 : ymm2);
        if (compare) c.not_(eax);
        Label full, done;
        c.test(eax, eax);
        c.jz(full);
        c.bsf(eax, eax);
        c.add(rbx, rax);
        if (compare) c.add(rbp, rax);
        if (counted) c.sub(rsi, rax);
        c.jmp(done);
        c.L(full);
        c.add(rbx, 32);
        if (compare) c.add(rbp, 32);
        if (counted) c.sub(rsi, 32);
        c.L(done);
    }
    if (copy || fill) {
        c.add(rbx, step);
        if (copy) c.add(rbp, step);
        c.sub(rsi, iters);
    }
    for (size_t i = first; i < trap_records.size(); ++i)
        trap_records[i].resume_offset = static_cast<u32>(c.getSize());
    c.vzeroupper();
    c.L(scalar);
}

void OwnCompiler::EmitHleMemcpy(Label& generic) {
    // Only scratch registers are modified, and the ranges are disjoint.
    // Replaying the copy is safe on a protected page, even after a partial copy.
    const auto access = [&] {
        if (!opts.fastmem_traps) return;
        NxCpu::Aot::Fault::Site site;
        site.kind = NxCpu::Aot::Fault::RetryCopy;
        site.host_offset = static_cast<u32>(c.getSize());
        site.resume_offset = static_cast<u32>(generic.getAddress() - buf_ptr);
        trap_records.push_back(site);
        ++trap_sites;
    };
    if (opts.preempt_check) {
        c.cmp(dword[r15 + kStHalt], 0);
        c.jne(generic, CodeGenerator::T_NEAR);
        c.cmp(rsi, 65536); // bound time until the next cooperative poll
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    // Overlapping buffers keep the guest routine: the result then depends on its copy order
    c.mov(rax, rbx);
    c.sub(rax, rbp);
    c.cmp(rax, rsi);
    c.jb(generic, CodeGenerator::T_NEAR);
    c.mov(rax, rbp);
    c.sub(rax, rbx);
    c.cmp(rax, rsi);
    c.jb(generic, CodeGenerator::T_NEAR);
    // Emit native x86-64 memcpy (zero-frame leaf: rbx=X0=dst, rbp=X1=src, rsi=X2=len, r13=LR, r14=membase)
    // rcx = host dst (r14 + rbx), rdx = host src (r14 + rbp)
    Label lt32, lt16, lt8, lt4, gt64, loop128, tail64, tail_final, done, done_avx, finish;
    c.lea(rcx, ptr[r14 + rbx]);
    c.lea(rdx, ptr[r14 + rbp]);
    c.cmp(rsi, 32);
    c.jb(lt32, CodeGenerator::T_NEAR);
    c.cmp(rsi, 64);
    c.ja(gt64, CodeGenerator::T_NEAR);
    // 32..64 bytes: 2 overlapping 32-byte AVX2 loads/stores (branchless straight line)
    access(); c.vmovdqu(ymm0, yword[rdx]);
    access(); c.vmovdqu(ymm1, yword[rdx + rsi - 32]);
    access(); c.vmovdqu(yword[rcx], ymm0);
    access(); c.vmovdqu(yword[rcx + rsi - 32], ymm1);
    c.L(done_avx);
    c.vzeroupper();
    c.L(done);
    c.jmp(finish, CodeGenerator::T_NEAR);

    // > 64 bytes: 128-byte unrolled loop (2 x zmm or 4 x ymm) + overlapping 64-byte tail
    c.L(gt64);
    c.mov(r9, rsi);
    c.cmp(r9, 128);
    c.jb(tail64, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop128);
    static const Xbyak::util::Cpu cpu;
    if (cpu.has(Xbyak::util::Cpu::tAVX512F)) {
        access(); c.vmovdqu64(zmm0, zword[rdx]);
        access(); c.vmovdqu64(zmm1, zword[rdx + 64]);
        access(); c.vmovdqu64(zword[rcx], zmm0);
        access(); c.vmovdqu64(zword[rcx + 64], zmm1);
    } else {
        access(); c.vmovdqu(ymm0, yword[rdx]);
        access(); c.vmovdqu(ymm1, yword[rdx + 32]);
        access(); c.vmovdqu(ymm2, yword[rdx + 64]);
        access(); c.vmovdqu(ymm3, yword[rdx + 96]);
        access(); c.vmovdqu(yword[rcx], ymm0);
        access(); c.vmovdqu(yword[rcx + 32], ymm1);
        access(); c.vmovdqu(yword[rcx + 64], ymm2);
        access(); c.vmovdqu(yword[rcx + 96], ymm3);
    }
    c.add(rdx, 128);
    c.add(rcx, 128);
    c.sub(r9, 128);
    c.cmp(r9, 128);
    c.jae(loop128, CodeGenerator::T_AUTO);
    c.L(tail64);
    c.test(r9, r9);
    c.jz(done_avx, CodeGenerator::T_AUTO);
    c.cmp(r9, 64);
    c.jbe(tail_final, CodeGenerator::T_AUTO);
    access(); c.vmovdqu(ymm0, yword[rdx]);
    access(); c.vmovdqu(ymm1, yword[rdx + 32]);
    access(); c.vmovdqu(yword[rcx], ymm0);
    access(); c.vmovdqu(yword[rcx + 32], ymm1);
    c.L(tail_final);
    c.lea(rcx, ptr[r14 + rbx]);
    c.lea(rdx, ptr[r14 + rbp]);
    access(); c.vmovdqu(ymm0, yword[rdx + rsi - 64]);
    access(); c.vmovdqu(ymm1, yword[rdx + rsi - 32]);
    access(); c.vmovdqu(yword[rcx + rsi - 64], ymm0);
    access(); c.vmovdqu(yword[rcx + rsi - 32], ymm1);
    c.vzeroupper();
    c.jmp(finish, CodeGenerator::T_NEAR);

    // 0..31 bytes
    c.L(lt32);
    c.cmp(rsi, 16);
    c.jb(lt16, CodeGenerator::T_AUTO);
    access(); c.vmovups(xmm0, xword[rdx]);
    access(); c.vmovups(xmm1, xword[rdx + rsi - 16]);
    access(); c.vmovups(xword[rcx], xmm0);
    access(); c.vmovups(xword[rcx + rsi - 16], xmm1);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(lt16);
    c.cmp(rsi, 8);
    c.jb(lt8, CodeGenerator::T_AUTO);
    access(); c.mov(rax, qword[rdx]);
    access(); c.mov(r9, qword[rdx + rsi - 8]);
    access(); c.mov(qword[rcx], rax);
    access(); c.mov(qword[rcx + rsi - 8], r9);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(lt8);
    c.cmp(rsi, 4);
    c.jb(lt4, CodeGenerator::T_AUTO);
    access(); c.mov(eax, dword[rdx]);
    access(); c.mov(r9d, dword[rdx + rsi - 4]);
    access(); c.mov(dword[rcx], eax);
    access(); c.mov(dword[rcx + rsi - 4], r9d);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(lt4);
    c.test(rsi, rsi);
    c.jz(done, CodeGenerator::T_AUTO);
    access(); c.mov(al, byte[rdx]);
    c.mov(r9, rsi);
    c.shr(r9, 1);
    access(); c.mov(r9b, byte[rdx + r9]);
    access(); c.mov(byte[rcx], al);
    access(); c.mov(al, byte[rdx + rsi - 1]);
    c.mov(rdx, rsi);
    c.shr(rdx, 1);
    access(); c.mov(byte[rcx + rdx], r9b);
    access(); c.mov(byte[rcx + rsi - 1], al);
    c.jmp(finish, CodeGenerator::T_NEAR);

    // Write-track marks for the pages written, as the guest stores would set them
    c.L(finish);
    if (!opts.hw_write_track) {
        Label loop, skip, cold, back;
        c.test(rsi, rsi);
        c.jz(skip, CodeGenerator::T_NEAR);
        c.mov(r9, rbx);
        c.shr(r9, 12);
        c.lea(r10, ptr[rbx + rsi - 1]);
        c.shr(r10, 12);
        c.mov(rax, qword[r15 + kStWtMap]);
        c.L(loop);
        c.cmp(byte[rax + r9], 0);
        c.je(cold, CodeGenerator::T_NEAR);
        c.L(back);
        c.add(r9, 1);
        c.cmp(r9, r10);
        c.jbe(loop, CodeGenerator::T_NEAR);
        c.L(skip);
        c.mov(rax, r13);
        c.ret();
        c.L(cold);  // from the function entry: rsp % 16 == 8
        c.sub(rsp, kColdSubZero);
        c.mov(qword[rsp + 0x60], r8);
        c.mov(qword[rsp + 0x68], r9);
        c.mov(qword[rsp + 0x70], r10);
        if (PinX8()) c.mov(qword[rsp + 0x78], r11);
        c.mov(rcx, r15);
        c.mov(rdx, r9);
        c.call(qword[r15 + kStMark]);
        c.mov(r8, qword[rsp + 0x60]);
        c.mov(r9, qword[rsp + 0x68]);
        c.mov(r10, qword[rsp + 0x70]);
        if (PinX8()) c.mov(r11, qword[rsp + 0x78]);
        c.mov(rax, qword[r15 + kStWtMap]);
        c.add(rsp, kColdSubZero);
        c.jmp(back, CodeGenerator::T_NEAR);
    } else {
        c.mov(rax, r13);
        c.ret();
    }
}

std::string OwnCompiler::Run(size_t& entry_offset, size_t& code_size, u32& traps, u32& calls) {
    const size_t nb = fn.blocks.size();
    labels.resize(nb);
    block_of_pc_index.assign(nb * 2, -1);
    for (size_t k = 0; k < nb; ++k) {
        const auto kind = static_cast<BlockKind>(fn.blocks[k].kind);
        if (kind == BlockKind::Call || kind == BlockKind::CallIndirect || (host_entry && kind == BlockKind::TailCall)) {
            has_calls = true;
        }
        for (int s = 0; s < 2; ++s) {
            block_of_pc_index[k * 2 + s] = BlockIndex(fn.blocks[k].succ[s]);
        }
    }
    ChoosePins();
    hle_memcpy = HleMemcpyEligible();
    FlowFlags();

    // Inline prologue at offset 0 for guest functions (avoids `jmp labels[0]` on every call).
    // If zero_frame ends up true, entry_offset skips the 7-byte `sub rsp, imm32`.
    size_t labels0_off = 0;
    if (!host_entry) {
        c.L(fn_entry);
        sub_rsp_patches.push_back(c.getSize());
        c.sub(rsp, 0x12345678);  // 7 bytes: 48 81 EC <imm32>
        if (needs_entry_prologue) {
            LoadLocalPins();
            if (use_self_entry) {
                c.jmp(labels[0], CodeGenerator::T_AUTO);
                c.align(16);
                c.L(fn_self_entry);
                sub_rsp_patches.push_back(c.getSize());
                c.sub(rsp, 0x12345678);
            }
        } else {
            c.align(16);  // keep labels[0] 16-byte aligned for zero_frame entry
        }
        labels0_off = c.getSize();
    }

    for (size_t bi = 0; bi < nb && error.empty(); ++bi) {
        const BlockRec& b = fn.blocks[bi];
        PrepareBlock(bi);
        if (!error.empty()) {
            break;
        }
        if (bi > 0 && bi < is_loop_header.size() && is_loop_header[bi]) {
            c.align(16);
        }
        c.L(labels[bi]);
        if (opts.preempt_check && (bi == 0 || (bi < is_loop_header.size() && is_loop_header[bi]))) {
            Label preempt_cold;
            c.cmp(dword[r15 + kStHalt], 0);
            c.jne(preempt_cold, CodeGenerator::T_NEAR);
            const u64 block_pc = b.pc;
            deferred.push_back([this, preempt_cold, block_pc, bi]() mutable {
                c.L(preempt_cold);
                if (HasLocalPins()) {
                    FlushLocalPins(may_def_in[bi]);
                }
                c.mov(rax, block_pc);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitPreempt);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
        }
        if (poll_only[bi]) c.L(after_poll[bi]);
        static const Xbyak::util::Cpu cpu;
        if (!bi && !host_entry && fn.byte_loop != ByteLoop::None && !HasLocalPins() &&
            cpu.has(Xbyak::util::Cpu::tAVX2)) EmitByteLoop(fn.byte_loop);
        bool open = true;
        for (u32 k = 0; k < b.num_insts && error.empty(); ++k) {
            if (!LowerInst(b.first_inst + k)) {
                open = false;
                break;
            }
        }
        if (open && error.empty()) {
            Terminal(bi);
        }
    }
    if (!error.empty()) {
        return error;
    }

    zero_frame = !host_entry && !has_calls && max_slots == 0 && !needs_entry_prologue;
    for (auto& d : deferred) {
        d();
    }
    if (wt_cold_count >= 2) {
        c.L(wt_mark_thunk);
        c.push(rdx);
        c.mov(byte[rcx + rax], 1);
        for (int off : {344, 348}) {
            Label next;
            c.shr(rax, 9);
            c.mov(edx, dword[r15 + off]);
            c.test(edx, edx);
            c.jz(next);
            c.add(rdx, rax);
            c.mov(byte[rcx + rdx], 1);
            c.L(next);
        }
        c.pop(rdx);
        c.ret();
    }
    if (fp_cold_count >= 2) {
        c.L(cold_save_thunk);
        for (int k = 0; k < 7; ++k) {
            c.mov(qword[rsp + 8 + kGprSave + 8 * k], R(kVolatileGpr[k]));
        }
        for (int r = 0; r < 6; ++r) {
            c.vmovups(ptr[rsp + 8 + kXmmSave + 16 * r], X(r));
        }
        c.ret();
        c.L(cold_restore_thunk);
        for (int k = 0; k < 7; ++k) {
            c.mov(R(kVolatileGpr[k]), qword[rsp + 8 + kGprSave + 8 * k]);
        }
        for (int r = 0; r < 6; ++r) {
            c.vmovups(X(r), ptr[rsp + 8 + kXmmSave + 16 * r]);
        }
        c.ret();
    }

    if (zero_frame) {
        // Zero-frame leaf function: entry is directly at labels[0] (skipping placeholder `sub rsp`),
        // and every normal Return executes `ret` inline without a prologue/epilogue jump.
        c.L(epi);
        c.L(epi_raw);
        c.ret();
        if (!tail_patches.empty()) {
            c.L(tail_epi);
            c.jmp(rax);
            for (size_t off : tail_patches) {
                buf_ptr[off + 0] = 0xFF;  // jmp rax
                buf_ptr[off + 1] = 0xE0;
                buf_ptr[off + 2] = 0x90;
                buf_ptr[off + 3] = 0x90;
                buf_ptr[off + 4] = 0x90;
            }
        }
        for (size_t off : return_patches) {
            buf_ptr[off] = 0xC3;  // ret
        }
        entry_offset = labels0_off;
    } else if (!host_entry) {
        // Framed guest function: patch inline `sub rsp, frame` prologues and inline `add rsp, frame; ret`.
        const u32 frame = static_cast<u32>(8 + 16 * max_slots);
        for (size_t off : sub_rsp_patches) {
            std::memcpy(buf_ptr + off + 3, &frame, 4);
        }
        for (size_t off : return_patches) {
            std::memcpy(buf_ptr + off + 3, &frame, 4);
        }
        entry_offset = 0;
        c.L(epi);
        if (HasLocalPins() && !per_exit_flush) {
            FlushLocalPins();
        }
        c.L(epi_raw);
        c.add(rsp, frame);
        c.ret();
        if (!tail_patches.empty()) {
            c.L(tail_epi);
            c.add(rsp, frame);
            c.jmp(rax);
        }
    } else {
        // Host entry (called from C++ with Windows/SysV ABI): save host callee-saved regs,
        // load all global guest pins, run, then flush all global guest pins back to GuestState.
        const int pushes[8] = {3, 5, 6, 7, 12, 13, 14, 15};
        const int xsave_off = 16 * max_slots;
        int frame = xsave_off + 16 * 10;  // xmm6..xmm15
        frame = (frame + 15) & ~15;
        if ((8 + 8 * 8) % 16 != 0) {
            frame += 8;
        }
        c.align(16);
        entry_offset = c.getSize();
        for (int r : pushes) {
            c.push(R(r));
        }
        c.sub(rsp, frame);
        for (int k = 0; k < 10; ++k) {
            c.vmovups(ptr[rsp + xsave_off + 16 * k], X(6 + k));
        }
#ifdef _WIN32
        c.mov(r15, rcx);
        c.mov(r14, rdx);
#else
        c.mov(r15, rdi);
        c.mov(r14, rsi);
#endif
        LoadAllPins();
        c.jmp(labels[0], CodeGenerator::T_NEAR);
        c.L(epi);
        c.L(epi_raw);
        FlushAllPins();
        for (int k = 0; k < 10; ++k) {
            c.vmovups(X(6 + k), ptr[rsp + xsave_off + 16 * k]);
        }
        c.vzeroupper();
        c.add(rsp, frame);
        for (int k = 7; k >= 0; --k) {
            c.pop(R(pushes[k]));
        }
        c.ret();
    }
    Label hle_entry;
    if (hle_memcpy) {
        // Native copy in front of the guest routine, which stays for overlapping buffers
        c.align(16);
        c.L(hle_entry);
        const size_t hle_off = c.getSize();
        EmitHleMemcpy(zero_frame ? labels[0] : fn_entry);
        entry_offset = hle_off;
    }
    if (!host_entry && fn.needs_default_fpcr) {
        // Every external entry, including slot/indirect calls, passes this guard.
        // Supports FPCR = 0 and FPCR = FZ (0x01000000); unwind to Dynarmic for any other FPCR bits.
        c.align(16);
        entry_offset = c.getSize();
        c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
        c.jz(hle_memcpy ? hle_entry : (zero_frame ? labels[0] : fn_entry), CodeGenerator::T_NEAR);
        c.mov(rax, fn.entry);
        c.mov(qword[r15 + kStPC], rax);
        SetExit(AotExitFpcr);
        c.xor_(eax, eax);
        c.ret();
    }
    // A cold entry adapter supplies the block address in RAX and guest PC
    // in RCX. Reload *all* local pins: skip-entry facts only apply at block 0.
    // The guest ABI reserves RAX as scratch throughout ReloadLocalPins.
    if (!host_entry && (opts.ToIrOptionFlags() & IrOptResumeEntries)) {
        std::vector<bool> candidate = is_loop_header;
        candidate.resize(nb);
        for (size_t bi = 0; bi < nb; ++bi) {
            const auto kind = static_cast<BlockKind>(fn.blocks[bi].kind);
            const int next = block_of_pc_index[2 * bi];
            if ((kind == BlockKind::Call || kind == BlockKind::CallIndirect) && next > 0) candidate[next] = true;
        }
        const u32 prologue = static_cast<u32>(c.getSize());
        for (size_t bi = 1; bi < nb; ++bi) {
            const auto& b = fn.blocks[bi];
            if (!candidate[bi] || !b.independent_inputs || !b.guest_insts ||
                b.kind == static_cast<u32>(BlockKind::Exit)) continue;
            resumes.push_back({static_cast<u32>(labels[bi].getAddress() - buf_ptr), prologue, b.pc});
        }
        if (!resumes.empty()) {
            Label halt, fpcr;
            c.cmp(dword[r15 + kStHalt], 0);
            c.jne(halt, CodeGenerator::T_NEAR);
            if (fn.needs_default_fpcr) {
                c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
                c.jne(fpcr, CodeGenerator::T_NEAR);
            }
            if (!zero_frame) c.sub(rsp, static_cast<u32>(8 + 16 * max_slots));
            if (HasLocalPins()) ReloadLocalPins();
            c.jmp(rax);
            const auto stop = [&](Label& label, AotExitReason reason) {
                c.L(label);
                c.mov(qword[r15 + kStPC], rcx);
                SetExit(reason);
                c.xor_(eax, eax);
                c.ret();
            };
            stop(halt, AotExitPreempt);
            if (fn.needs_default_fpcr) stop(fpcr, AotExitFpcr);
        }
    }
    code_size = c.getSize();
    traps = trap_sites;
    calls = call_sites;
    return {};
}

}  // namespace

std::string CompileFunctionX64(FunctionIR src, const AotCompilerOptions& opts, CompiledBlob& out, bool host_entry) {
    // Xbyak writes only the emitted prefix. Reuse the workspace across jobs on this worker.
    static thread_local std::vector<u8> buffer(4u << 20);
    size_t entry = 0, size = 0;
    u32 traps = 0, calls = 0;
    bool hle_memcpy = false;
    std::vector<RelocRec> relocs;
    std::vector<NxCpu::Aot::Fault::Site> trap_list;
    try {
        src.abi_known = src.abi_known && opts.verified_abi;  // facts only with the option
        const FunctionIR opt = host_entry ? std::move(src)
                                          : OptimizeFunctionIR(std::move(src), opts.aapcs_abi, opts.preempt_check);
        OwnCompiler oc(opt, buffer.data(), buffer.size(), opts, host_entry);
        std::string err = oc.Run(entry, size, traps, calls);
        if (!err.empty()) {
            return err;
        }
        hle_memcpy = oc.hle_memcpy;
        out.resumes = std::move(oc.resumes);
        relocs = oc.TakeSlotRelocs();
        trap_list = oc.TakeTrapSites();
    } catch (const std::exception& e) {
        return std::string("xbyak: ") + e.what();
    }
    out.code.assign(buffer.data(), buffer.data() + size);
    out.relocs = std::move(relocs);
    out.traps = std::move(trap_list);
    out.entry_offset = static_cast<u32>(entry);
    out.trap_sites = traps;
    out.call_sites = calls;
    out.hle_memcpy = hle_memcpy;
    return {};
}

bool EmitHostEntryTrampoline(std::vector<u8>& out_code, bool run_until_exit, bool pin_x8) {
    // uint64_t trampoline(AotGuestState* st, uint8_t* membase, const void* target_fn)
    u8 buf[1024]{};
    try {
        CodeGenerator c(sizeof(buf), buf);
#ifdef _WIN32
        constexpr int kPushes[8] = {3, 5, 6, 7, 12, 13, 14, 15};  // rbx, rbp, rsi, rdi, r12..r15
        for (int r : kPushes) c.push(Reg64(r));
        // Entry rsp%16==8; 8 pushes -> rsp%16==8; sub 168 -> rsp%16==0 (160B for xmm6..xmm15 + 8B align)
        c.sub(rsp, 168);
        for (int k = 0; k < 10; ++k) {
            c.vmovups(ptr[rsp + 16 * k], Xmm(6 + k));
        }
        c.mov(r15, rcx);
        c.mov(r14, rdx);
        c.mov(rax, r8);
#else
        constexpr int kPushes[6] = {3, 5, 12, 13, 14, 15};  // rbx, rbp, r12..r15
        for (int r : kPushes) c.push(Reg64(r));
        c.sub(rsp, 8);  // rsp%16==0
        c.mov(r15, rdi);
        c.mov(r14, rsi);
        c.mov(rax, rdx);
#endif
        // Save host MXCSR and load guest MXCSR (0x1F80 default, 0x9FC0 when FPCR.FZ bit 24 is set).
#ifdef _WIN32
        constexpr int kHostMxcsrOff = 160;
        constexpr int kGuestMxcsrOff = 164;
#else
        c.sub(rsp, 16);
        constexpr int kHostMxcsrOff = 0;
        constexpr int kGuestMxcsrOff = 4;
#endif
        c.vstmxcsr(dword[rsp + kHostMxcsrOff]);
        c.mov(ecx, 0x1F80u);
        c.mov(edx, 0x9FC0u);
        c.test(dword[r15 + offsetof(AotGuestState, fpcr)], 0x01000000u);
        c.cmovnz(ecx, edx);
        c.mov(dword[rsp + kGuestMxcsrOff], ecx);
        c.vldmxcsr(dword[rsp + kGuestMxcsrOff]);
        if (pin_x8) c.mov(r11, qword[r15 + kStX + 8 * 8]);
        // Load unified global guest register ABI from AotGuestState (r15)
        for (const auto& [gr, hr] : kGlobalGprPins) {
            const int off = (gr == 31) ? kStSP : kStX + 8 * gr;
            c.mov(Reg64(hr), qword[r15 + off]);
        }
        for (const auto& [q, hx] : kGlobalXmmPins) {
            c.vmovdqu(Xmm(hx), ptr[r15 + kStV + 16 * q]);
        }
        // Return chains stay in the guest ABI. Only spill pins and restore
        // the host context at a miss, an exit or the requested chain limit.
        Label invoke, done;
        c.L(invoke);
        c.call(rax);
        c.test(rax, rax);
        c.jz(done, CodeGenerator::T_NEAR);
        if (!run_until_exit) {
            c.dec(dword[r15 + offsetof(AotGuestState, chain_left)]);
            c.jz(done, CodeGenerator::T_NEAR);
        }
        c.cmp(dword[r15 + kStHalt], 0);
        c.jne(done, CodeGenerator::T_NEAR);
        EmitTargetProbe(c, rax, rdx, rcx, done);
        c.mov(rax, qword[rdx + offsetof(AotDispatchTable::Target, host)]);
        c.jmp(invoke, CodeGenerator::T_NEAR);
        c.L(done);
        if (pin_x8) c.mov(qword[r15 + kStX + 8 * 8], r11);
        // Flush unified global guest register ABI back to AotGuestState (r15)
        for (const auto& [gr, hr] : kGlobalGprPins) {
            const int off = (gr == 31) ? kStSP : kStX + 8 * gr;
            c.mov(qword[r15 + off], Reg64(hr));
        }
        for (const auto& [q, hx] : kGlobalXmmPins) {
            c.vmovdqu(ptr[r15 + kStV + 16 * q], Xmm(hx));
        }
        c.vldmxcsr(dword[rsp + kHostMxcsrOff]);
#ifdef _WIN32
        for (int k = 0; k < 10; ++k) {
            c.vmovups(Xmm(6 + k), ptr[rsp + 16 * k]);
        }
        c.vzeroupper();
        c.add(rsp, 168);
        for (int k = 7; k >= 0; --k) c.pop(Reg64(kPushes[k]));
#else
        c.vzeroupper();
        c.add(rsp, 24);
        for (int k = 5; k >= 0; --k) c.pop(Reg64(kPushes[k]));
#endif
        c.ret();
        out_code.assign(buf, buf + c.getSize());
        return true;
    } catch (...) {
        return false;
    }
}

bool EmitMissingTargetStub(u64 target_pc, std::vector<u8>& out_code) {
    u8 buf[64]{};
    try {
        CodeGenerator c(sizeof(buf), buf);
        c.mov(rax, target_pc);
        c.mov(qword[r15 + kStPC], rax);
        c.mov(dword[r15 + kStExit], static_cast<u32>(AotExitUnsupported));
        c.xor_(eax, eax);
        c.ret();
        out_code.assign(buf, buf + c.getSize());
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace NxCpu::Aot::Internal
#else
#include "aot_ir_types.h"
namespace NxCpu::Aot::Internal {
std::string CompileFunctionX64(FunctionIR, const AotCompilerOptions&, CompiledBlob&, bool) { return "x86-64 host required"; }
bool EmitHostEntryTrampoline(std::vector<u8>&, bool, bool) { return false; }
bool EmitMissingTargetStub(u64, std::vector<u8>&) { return false; }
}
#endif
