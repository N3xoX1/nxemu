// C2.0 spike: function-wide CFG + SSA optimization pipeline for the own x64 backend.
#include "aot_ir_types.h"
#include "aot_cfg.h"
#include "aot_flag_chain.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <vector>

#include "dynarmic/ir/acc_type.h"
#include "dynarmic/ir/opcodes.h"

namespace NxCpu::Aot::Internal {
namespace {

using Op = Dynarmic::IR::Opcode;
constexpr u16 O(Op o) { return static_cast<u16>(o); }

constexpr u16 kU32 = 1 << 8, kU64 = 1 << 9, kU128 = 1 << 10;

bool IsPseudo(u16 o) {
    return o == O(Op::GetNZCVFromOp) || o == O(Op::GetCarryFromOp) || o == O(Op::GetOverflowFromOp);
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

bool IsGuestGprWrite(u16 o) {
    return o == O(Op::A64SetX) || o == O(Op::A64SetW) || o == O(Op::A64SetSP);
}

bool IsGuestQWrite(u16 o) {
    return o == O(Op::A64SetQ) || o == O(Op::A64SetD) || o == O(Op::A64SetS);
}

bool MayBarrier(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64CallSupervisor:
    case Op::A64ExceptionRaised:
    case Op::A64DataCacheOperationRaised:
    case Op::A64InstructionCacheOperationRaised:
    case Op::A64DataSynchronizationBarrier:
    case Op::A64DataMemoryBarrier:
    case Op::A64InstructionSynchronizationBarrier:
        return true;
    default:
        return false;
    }
}

bool HasSideEffect(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64SetX: case Op::A64SetW: case Op::A64SetSP:
    case Op::A64SetQ: case Op::A64SetD: case Op::A64SetS:
    case Op::A64SetNZCV: case Op::A64SetNZCVRaw: case Op::A64SetPC: case Op::A64SetCheckBit:
    case Op::A64ExclusiveReadMemory8: case Op::A64ExclusiveReadMemory16:
    case Op::A64ExclusiveReadMemory32: case Op::A64ExclusiveReadMemory64: case Op::A64ExclusiveReadMemory128:
    case Op::A64ExclusiveWriteMemory8: case Op::A64ExclusiveWriteMemory16:
    case Op::A64ExclusiveWriteMemory32: case Op::A64ExclusiveWriteMemory64: case Op::A64ExclusiveWriteMemory128:
    case Op::A64SetFPCR: case Op::A64SetFPSR:
    case Op::VectorSignedSaturatedNarrowToUnsigned16: case Op::VectorSignedSaturatedNarrowToUnsigned32:
    case Op::VectorSignedSaturatedNarrowToSigned16: case Op::VectorSignedSaturatedNarrowToSigned32:
    case Op::A64SetTPIDR: case Op::A64ClearExclusive:
    case Op::A64DataMemoryBarrier: case Op::A64DataSynchronizationBarrier: case Op::A64InstructionSynchronizationBarrier:
    case Op::A64CallSupervisor: case Op::A64ExceptionRaised: case Op::A64DataCacheOperationRaised:
    case Op::A64InstructionCacheOperationRaised: case Op::PushRSB:
    case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32:
    case Op::A64WriteMemory64: case Op::A64WriteMemory128:
    case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32:
    case Op::A64ReadMemory64: case Op::A64ReadMemory128:  // preserve potential memory traps
    case Op::Void:
        return true;
    default:
        return false;
    }
}

s64 PlainWriteBytes(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64WriteMemory8: return 1;
    case Op::A64WriteMemory16: return 2;
    case Op::A64WriteMemory32: return 4;
    case Op::A64WriteMemory64: return 8;
    case Op::A64WriteMemory128: return 16;
    default: return 0;
    }
}

int NumInternalSuccs(u32 kind) {
    switch (static_cast<BlockKind>(kind)) {
    case BlockKind::Jump:
    case BlockKind::Call:
    case BlockKind::CallIndirect:
        return 1;
    case BlockKind::Cond:
    case BlockKind::CheckBit:
        return 2;
    default:
        return 0;
    }
}

void BuildCFG(const FunctionIR& fn, std::vector<std::vector<size_t>>& succs, std::vector<std::vector<size_t>>& preds,
              std::vector<bool>& reachable) {
    const size_t nb = fn.blocks.size();
    succs.assign(nb, {});
    preds.assign(nb, {});
    for (size_t bi = 0; bi < nb; ++bi) {
        const int ns = NumInternalSuccs(fn.blocks[bi].kind);
        for (int s = 0; s < ns; ++s) {
            const int t = NxCpu::Aot::Cfg::Find(fn.blocks, fn.blocks[bi].succ[s]);
            if (t >= 0) {
                succs[bi].push_back(static_cast<size_t>(t));
                preds[static_cast<size_t>(t)].push_back(bi);
            }
        }
        if (static_cast<BlockKind>(fn.blocks[bi].kind) == BlockKind::IndirectJump) {
            if (std::map<u64, std::vector<u64>>::const_iterator it = fn.indirect_targets.find(fn.blocks[bi].end_pc); it != fn.indirect_targets.end()) {
                for (u64 tgt : it->second) {
                    const int t = NxCpu::Aot::Cfg::Find(fn.blocks, tgt);
                    if (t >= 0) {
                        succs[bi].push_back(static_cast<size_t>(t));
                        preds[static_cast<size_t>(t)].push_back(bi);
                    }
                }
            }
        }
    }
    reachable.assign(nb, false);
    if (nb == 0) return;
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

// Pass 1: Prune unreachable blocks and merge A -> B when A is unconditional Jump and B has sole pred A.
void MergeSinglePredBlocks(FunctionIR& fn) {
    const size_t nb = fn.blocks.size();
    if (nb <= 1) return;

    std::vector<std::vector<size_t>> succs, preds;
    std::vector<bool> reachable;
    BuildCFG(fn, succs, preds, reachable);

    // Track per-block instruction index lists so we can splice cleanly before compacting
    std::vector<std::vector<u32>> blk_insts(nb);
    for (size_t bi = 0; bi < nb; ++bi) {
        const BlockRec& b = fn.blocks[bi];
        blk_insts[bi].reserve(b.num_insts);
        for (u32 k = 0; k < b.num_insts; ++k) {
            blk_insts[bi].push_back(b.first_inst + k);
        }
    }

    // Count reachable predecessors of each block
    std::vector<int> pred_cnt(nb, 0);
    for (size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi]) continue;
        for (size_t s : succs[bi]) {
            ++pred_cnt[s];
        }
    }

    std::vector<bool> dead(nb, false);
    for (size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi]) dead[bi] = true;
    }

    bool any_change = false;
    for (bool progress = true; progress;) {
        progress = false;
        for (size_t a = 0; a < nb; ++a) {
            if (dead[a] || fn.blocks[a].kind != static_cast<u32>(BlockKind::Jump)) continue;
            const int tb = NxCpu::Aot::Cfg::Find(fn.blocks, fn.blocks[a].succ[0]);
            if (tb <= 0 || static_cast<size_t>(tb) == a) continue;
            const size_t b = static_cast<size_t>(tb);
            if (dead[b] || pred_cnt[b] != 1) continue;
            // Don't merge blocks that end in SVC/Exception into another block (end_pc semantics)
            bool a_has_barrier = false;
            for (u32 idx : blk_insts[a]) {
                if (MayBarrier(fn.insts[idx].opcode)) {
                    a_has_barrier = true;
                    break;
                }
            }
            if (a_has_barrier) continue;

            // Splice B into A
            blk_insts[a].insert(blk_insts[a].end(), blk_insts[b].begin(), blk_insts[b].end());
            blk_insts[b].clear();
            fn.blocks[a].kind = fn.blocks[b].kind;
            fn.blocks[a].cond = fn.blocks[b].cond;
            fn.blocks[a].succ[0] = fn.blocks[b].succ[0];
            fn.blocks[a].succ[1] = fn.blocks[b].succ[1];
            fn.blocks[a].call_target = fn.blocks[b].call_target;
            fn.blocks[a].call_slot = fn.blocks[b].call_slot;
            fn.blocks[a].end_pc = fn.blocks[b].end_pc;
            fn.blocks[a].term_value = fn.blocks[b].term_value;
            fn.blocks[a].guest_insts += fn.blocks[b].guest_insts;
            dead[b] = true;
            progress = true;
            any_change = true;
        }
    }

    // Also compact if any blocks were unreachable
    bool any_dead = any_change;
    for (size_t bi = 0; bi < nb; ++bi) {
        if (dead[bi]) any_dead = true;
    }
    if (!any_dead) return;

    std::vector<u32> remap(fn.insts.size(), ~0u);
    std::vector<BlockRec> new_blocks;
    std::vector<InstRec> new_insts;
    new_blocks.reserve(nb);
    new_insts.reserve(fn.insts.size());

    for (size_t bi = 0; bi < nb; ++bi) {
        if (dead[bi]) continue;
        BlockRec br = fn.blocks[bi];
        br.first_inst = static_cast<u32>(new_insts.size());
        for (u32 old_idx : blk_insts[bi]) {
            remap[old_idx] = static_cast<u32>(new_insts.size());
            new_insts.push_back(fn.insts[old_idx]);
        }
        br.num_insts = static_cast<u32>(new_insts.size()) - br.first_inst;
        if (br.term_value != ~0u) {
            br.term_value = remap[br.term_value];
        }
        new_blocks.push_back(br);
    }

    for (InstRec& i : new_insts) {
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1) {
                i.args[a].ref = remap[i.args[a].ref];
            }
        }
    }
    fn.blocks = std::move(new_blocks);
    fn.insts = std::move(new_insts);
}

// Helper: does opcode `o` accept an immediate in arg slot `a` in OwnCompiler?
bool CanUseImm(const InstRec& i, int a) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::A64SetX: case Op::A64SetW:
        return a == 1;
    case Op::A64SetSP:
        return a == 0;
    case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64:
    case Op::And32: case Op::And64: case Op::Or32: case Op::Or64: case Op::Eor32: case Op::Eor64:
        return a == 1;
    case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32: case Op::A64WriteMemory64:
        return a == 2;
    case Op::ConditionalSelect32: case Op::ConditionalSelect64:
        return a == 1 || a == 2;
    case Op::A64SetCheckBit:
    case Op::IsZero32: case Op::IsZero64:
    case Op::TestBit:
    case Op::VectorBroadcast32: case Op::VectorBroadcast64:
        return a == 0;
    default:
        return false;
    }
}

bool IsCommutativeBinop(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::Add32: case Op::Add64:
    case Op::And32: case Op::And64:
    case Op::Or32: case Op::Or64:
    case Op::Eor32: case Op::Eor64:
        return true;
    default:
        return false;
    }
}

// Try to evaluate pure integer/bitwise ops on constant arguments.
bool EvalConstOp(const InstRec& i, const std::vector<bool>& is_c, const std::vector<u64>& c_val, u32 base, u64& out) {
    const auto get_c = [&](int a, u64& v) -> bool {
        if (i.args[a].kind == 2) {
            v = i.args[a].imm;
            return true;
        }
        if (i.args[a].kind == 1 && i.args[a].ref >= base && i.args[a].ref < base + is_c.size() &&
            is_c[i.args[a].ref - base]) {
            v = c_val[i.args[a].ref - base];
            return true;
        }
        return false;
    };
    const u16 o = i.opcode;
    u64 a = 0, b = 0, cin = 0;
    switch (static_cast<Op>(o)) {
    case Op::Add32:
        if (get_c(0, a) && get_c(1, b) && get_c(2, cin)) {
            out = static_cast<u32>(a) + static_cast<u32>(b) + (cin & 1);
            out &= 0xFFFFFFFFull;
            return true;
        }
        return false;
    case Op::Add64:
        if (get_c(0, a) && get_c(1, b) && get_c(2, cin)) {
            out = a + b + (cin & 1);
            return true;
        }
        return false;
    case Op::Sub32:
        if (get_c(0, a) && get_c(1, b) && get_c(2, cin)) {
            out = static_cast<u32>(a) + ~static_cast<u32>(b) + (cin & 1);
            out &= 0xFFFFFFFFull;
            return true;
        }
        return false;
    case Op::Sub64:
        if (get_c(0, a) && get_c(1, b) && get_c(2, cin)) {
            out = a + ~b + (cin & 1);
            return true;
        }
        return false;
    case Op::And32:
        if (get_c(0, a) && get_c(1, b)) { out = (a & b) & 0xFFFFFFFFull; return true; }
        return false;
    case Op::And64:
        if (get_c(0, a) && get_c(1, b)) { out = a & b; return true; }
        return false;
    case Op::Or32:
        if (get_c(0, a) && get_c(1, b)) { out = (a | b) & 0xFFFFFFFFull; return true; }
        return false;
    case Op::Or64:
        if (get_c(0, a) && get_c(1, b)) { out = a | b; return true; }
        return false;
    case Op::Eor32:
        if (get_c(0, a) && get_c(1, b)) { out = (a ^ b) & 0xFFFFFFFFull; return true; }
        return false;
    case Op::Eor64:
        if (get_c(0, a) && get_c(1, b)) { out = a ^ b; return true; }
        return false;
    case Op::AndNot32:
        if (get_c(0, a) && get_c(1, b)) { out = (a & ~b) & 0xFFFFFFFFull; return true; }
        return false;
    case Op::AndNot64:
        if (get_c(0, a) && get_c(1, b)) { out = a & ~b; return true; }
        return false;
    case Op::Not32:
        if (get_c(0, a)) { out = (~a) & 0xFFFFFFFFull; return true; }
        return false;
    case Op::Not64:
        if (get_c(0, a)) { out = ~a; return true; }
        return false;
    case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong:
        if (get_c(0, a)) { out = a & 0xFFull; return true; }
        return false;
    case Op::ZeroExtendHalfToWord: case Op::ZeroExtendHalfToLong:
        if (get_c(0, a)) { out = a & 0xFFFFull; return true; }
        return false;
    case Op::ZeroExtendWordToLong:
    case Op::LeastSignificantWord:
        if (get_c(0, a)) { out = a & 0xFFFFFFFFull; return true; }
        return false;
    case Op::LeastSignificantHalf:
        if (get_c(0, a)) { out = a & 0xFFFFull; return true; }
        return false;
    case Op::LeastSignificantByte:
        if (get_c(0, a)) { out = a & 0xFFull; return true; }
        return false;
    case Op::LogicalShiftLeft32:
        if (get_c(0, a) && get_c(1, b)) { const u32 s = static_cast<u32>(b & 0xFF); out = s >= 32 ? 0 : (static_cast<u32>(a) << s); return true; }
        return false;
    case Op::LogicalShiftLeft64:
        if (get_c(0, a) && get_c(1, b)) { const u32 s = static_cast<u32>(b & 0xFF); out = s >= 64 ? 0 : (a << s); return true; }
        return false;
    case Op::LogicalShiftRight32:
        if (get_c(0, a) && get_c(1, b)) { const u32 s = static_cast<u32>(b & 0xFF); out = s >= 32 ? 0 : (static_cast<u32>(a) >> s); return true; }
        return false;
    case Op::LogicalShiftRight64:
        if (get_c(0, a) && get_c(1, b)) { const u32 s = static_cast<u32>(b & 0xFF); out = s >= 64 ? 0 : (a >> s); return true; }
        return false;
    case Op::IsZero32:
        if (get_c(0, a)) { out = static_cast<u32>(a) == 0 ? 1 : 0; return true; }
        return false;
    case Op::IsZero64:
        if (get_c(0, a)) { out = a == 0 ? 1 : 0; return true; }
        return false;
    case Op::TestBit:
        if (get_c(0, a) && get_c(1, b)) { out = ((a >> (b & 63)) & 1); return true; }
        return false;
    default:
        return false;
    }
}

// Pass 2: Intra-block GuestState register forwarding (essential after merging single-pred blocks).
void ForwardBlockGuestState(FunctionIR& fn) {
    struct RegVal {
        u8 kind = 0;   // 0 = unknown, 1 = ref, 2 = imm
        u8 width = 0;  // 32 or 64 (or 128 for Q)
        u32 ref = 0;
        u64 imm = 0;
    };
    for (const BlockRec& b : fn.blocks) {
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;
        std::array<RegVal, 32> gpr{};
        std::array<RegVal, 32> vec{};
        std::vector<u32> fwd_ref(n, ~0u);
        std::vector<bool> has_imm(n, false);
        std::vector<u64> imm_val(n, 0);

        const auto resolve_arg = [&](ArgRec& arg) {
            if (arg.kind != 1 || arg.ref < base || arg.ref >= base + n) return;
            u32 r = arg.ref;
            while (r >= base && r < base + n && fwd_ref[r - base] != ~0u) {
                r = fwd_ref[r - base];
            }
            arg.ref = r;
        };

        for (u32 k = 0; k < n; ++k) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (!IsPseudo(o)) {
                for (int a = 0; a < i.nargs; ++a) {
                    resolve_arg(i.args[a]);
                    if (i.args[a].kind == 1 && i.args[a].ref >= base && i.args[a].ref < base + n &&
                        has_imm[i.args[a].ref - base] && CanUseImm(i, a)) {
                        i.args[a].kind = 2;
                        i.args[a].imm = imm_val[i.args[a].ref - base];
                        i.args[a].ref = 0;
                    }
                }
            }
            if (MayBarrier(o)) {
                gpr.fill(RegVal{});
                vec.fill(RegVal{});
                continue;
            }
            switch (static_cast<Op>(o)) {
            case Op::A64GetX: case Op::A64GetSP: {
                const int gg = GuestGprOf(i);
                const RegVal& rv = gpr[gg];
                if (rv.kind == 1 && rv.width == 64) {
                    fwd_ref[k] = rv.ref;
                    i.opcode = O(Op::Void);
                    i.nargs = 0;
                } else if (rv.kind == 2) {
                    has_imm[k] = true;
                    imm_val[k] = rv.imm;
                } else {
                    gpr[gg] = RegVal{1, 64, base + k, 0};
                }
                break;
            }
            case Op::A64GetW: {
                const int gg = GuestGprOf(i);
                const RegVal& rv = gpr[gg];
                if (rv.kind == 1 && rv.width == 32) {
                    fwd_ref[k] = rv.ref;
                    i.opcode = O(Op::Void);
                    i.nargs = 0;
                } else if (rv.kind == 2) {
                    has_imm[k] = true;
                    imm_val[k] = rv.imm & 0xFFFFFFFFull;
                } else if (rv.kind == 0) {
                    gpr[gg] = RegVal{1, 32, base + k, 0};
                }
                break;
            }
            case Op::A64SetX: case Op::A64SetSP: {
                const int gg = GuestGprOf(i);
                const int va = o == O(Op::A64SetSP) ? 0 : 1;
                if (i.args[va].kind == 2) {
                    gpr[gg] = RegVal{2, 64, 0, i.args[va].imm};
                } else if (i.args[va].kind == 1) {
                    gpr[gg] = RegVal{1, 64, i.args[va].ref, 0};
                } else {
                    gpr[gg] = RegVal{};
                }
                break;
            }
            case Op::A64SetW: {
                const int gg = GuestGprOf(i);
                if (i.args[1].kind == 2) {
                    gpr[gg] = RegVal{2, 64, 0, i.args[1].imm & 0xFFFFFFFFull};
                } else if (i.args[1].kind == 1) {
                    gpr[gg] = RegVal{1, 32, i.args[1].ref, 0};
                } else {
                    gpr[gg] = RegVal{};
                }
                break;
            }
            case Op::A64GetQ: {
                const int q = static_cast<int>(i.args[0].imm);
                if (vec[q].kind == 1 && vec[q].width == 128) {
                    fwd_ref[k] = vec[q].ref;
                    i.opcode = O(Op::Void);
                    i.nargs = 0;
                } else {
                    vec[q] = RegVal{1, 128, base + k, 0};
                }
                break;
            }
            case Op::A64SetQ: {
                const int q = static_cast<int>(i.args[0].imm);
                if (i.args[1].kind == 1) {
                    vec[q] = RegVal{1, 128, i.args[1].ref, 0};
                } else {
                    vec[q] = RegVal{};
                }
                break;
            }
            case Op::A64SetD: case Op::A64SetS: {
                const int q = static_cast<int>(i.args[0].imm);
                vec[q] = RegVal{};
                break;
            }
            default:
                break;
            }
        }
    }
}

// Pass 3: Inter-block reaching constant propagation on all 32 GPRs + constant folding + commutative imm swap.
void InterBlockConstProp(FunctionIR& fn) {
    const size_t nb = fn.blocks.size();
    if (nb == 0) return;

    std::vector<std::vector<size_t>> succs, preds;
    std::vector<bool> reachable;
    BuildCFG(fn, succs, preds, reachable);

    enum class Lat : u8 { Undef = 0, Const = 1, Varying = 2 };
    struct State {
        std::array<Lat, 32> tag{};
        std::array<u64, 32> val{};
        bool operator!=(const State& o) const { return tag != o.tag || val != o.val; }
    };
    const auto meet_reg = [](Lat& t, u64& v, Lat ot, u64 ov) {
        if (ot == Lat::Undef || t == Lat::Varying) return;
        if (t == Lat::Undef) {
            t = ot;
            v = ov;
        } else if (ot == Lat::Varying || v != ov) {
            t = Lat::Varying;
            v = 0;
        }
    };

    State entry_in;
    entry_in.tag.fill(Lat::Varying);

    std::vector<State> in_st(nb), out_st(nb);
    in_st[0] = entry_in;

    // Precompute which instructions have pseudo-op readers (never constant-fold away ops that feed flags)
    std::vector<bool> has_pseudo(fn.insts.size(), false);
    for (const InstRec& i : fn.insts) {
        if (IsPseudo(i.opcode) && i.args[0].kind == 1 && i.args[0].ref < has_pseudo.size()) {
            has_pseudo[i.args[0].ref] = true;
        }
    }

    const auto eval_block = [&](size_t bi, const State& st_in, std::vector<bool>* out_is_c,
                                std::vector<u64>* out_c_val) -> State {
        const BlockRec& b = fn.blocks[bi];
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;
        State st = st_in;
        std::vector<bool> is_c(n, false);
        std::vector<u64> c_val(n, 0);

        for (u32 k = 0; k < n; ++k) {
            const InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (MayBarrier(o)) {
                st.tag.fill(Lat::Varying);
                st.val.fill(0);
                continue;
            }
            if (o == O(Op::A64GetX) || o == O(Op::A64GetSP)) {
                const int gg = GuestGprOf(i);
                if (st.tag[gg] == Lat::Const) {
                    is_c[k] = true;
                    c_val[k] = st.val[gg];
                }
            } else if (o == O(Op::A64GetW)) {
                const int gg = GuestGprOf(i);
                if (st.tag[gg] == Lat::Const) {
                    is_c[k] = true;
                    c_val[k] = st.val[gg] & 0xFFFFFFFFull;
                }
            } else if (o == O(Op::A64SetX) || o == O(Op::A64SetW) || o == O(Op::A64SetSP)) {
                const int gg = GuestGprOf(i);
                const int va = o == O(Op::A64SetSP) ? 0 : 1;
                u64 v = 0;
                bool known = false;
                if (i.args[va].kind == 2) {
                    v = i.args[va].imm;
                    known = true;
                } else if (i.args[va].kind == 1 && i.args[va].ref >= base && i.args[va].ref < base + n &&
                           is_c[i.args[va].ref - base]) {
                    v = c_val[i.args[va].ref - base];
                    known = true;
                }
                if (known) {
                    st.tag[gg] = Lat::Const;
                    st.val[gg] = (o == O(Op::A64SetW)) ? (v & 0xFFFFFFFFull) : v;
                } else {
                    st.tag[gg] = Lat::Varying;
                    st.val[gg] = 0;
                }
            } else if (!has_pseudo[base + k]) {
                u64 folded = 0;
                if (EvalConstOp(i, is_c, c_val, base, folded)) {
                    is_c[k] = true;
                    c_val[k] = folded;
                }
            }
        }
        const BlockKind kind = static_cast<BlockKind>(b.kind);
        if (kind == BlockKind::Call || kind == BlockKind::CallIndirect) {
            st.tag.fill(Lat::Varying);
            st.val.fill(0);
        }
        if (out_is_c) *out_is_c = std::move(is_c);
        if (out_c_val) *out_c_val = std::move(c_val);
        return st;
    };

    // Only what already-evaluated blocks hand over counts, so a block never sees a register nobody
    // computed yet, and a state only ever goes from constant to varying. Both are needed to finish:
    // two loops feeding each other otherwise change their minds for ever.
    std::vector<bool> evaluated(nb, false);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            State st_in = in_st[bi];
            bool entered = bi == 0;
            if (bi != 0) {
                for (size_t p : preds[bi]) {
                    if (!reachable[p] || !evaluated[p]) continue;
                    entered = true;
                    for (int g = 0; g < 32; ++g) {
                        meet_reg(st_in.tag[g], st_in.val[g], out_st[p].tag[g], out_st[p].val[g]);
                    }
                }
            }
            if (!entered || (evaluated[bi] && !(st_in != in_st[bi]))) continue;
            changed |= !evaluated[bi];
            evaluated[bi] = true;
            in_st[bi] = st_in;
            const State st_out = eval_block(bi, st_in, nullptr, nullptr);
            if (st_out != out_st[bi]) {
                out_st[bi] = st_out;
                changed = true;
            }
        }
    }

    // Rewrite constant arguments into immediates (and swap commutative (imm, var) -> (var, imm))
    for (size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi]) continue;
        std::vector<bool> is_c;
        std::vector<u64> c_val;
        // External entries must accept arbitrary incoming register values.
        // Never expose a block specialized to its original predecessors.
        fn.blocks[bi].independent_inputs = std::all_of(in_st[bi].tag.begin(), in_st[bi].tag.end(),
                                                       [](Lat tag) { return tag == Lat::Varying; });
        eval_block(bi, in_st[bi], &is_c, &c_val);
        const BlockRec& b = fn.blocks[bi];
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;

        for (u32 k = 0; k < n; ++k) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity) || IsPseudo(o)) continue;

            // If commutative binary op has arg0 constant and arg1 non-constant, swap them so arg1 becomes imm!
            if (IsCommutativeBinop(o) && i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + n &&
                is_c[i.args[0].ref - base] && i.args[1].kind == 1 &&
                !(i.args[1].ref >= base && i.args[1].ref < base + n && is_c[i.args[1].ref - base])) {
                std::swap(i.args[0], i.args[1]);
            }

            for (int a = 0; a < i.nargs; ++a) {
                if (i.args[a].kind == 1 && i.args[a].ref >= base && i.args[a].ref < base + n &&
                    is_c[i.args[a].ref - base] && CanUseImm(i, a)) {
                    const u64 cv = c_val[i.args[a].ref - base];
                    // For 64-bit Add/Sub/And/Or/Eor, only substitute imm if it fits signed imm32 (else reg load is equivalent or better)
                    const bool is_alu64 = (o == O(Op::Add64) || o == O(Op::Sub64) || o == O(Op::And64) ||
                                           o == O(Op::Or64) || o == O(Op::Eor64));
                    if (is_alu64) {
                        const s64 sv = static_cast<s64>(cv);
                        if (sv < INT32_MIN || sv > INT32_MAX) continue;
                    }
                    i.args[a].kind = 2;
                    i.args[a].imm = cv;
                    i.args[a].ref = 0;
                }
            }
        }

        // Fold statically-known Cond / CheckBit terminators into unconditional Jump.
        BlockRec& mb = fn.blocks[bi];
        const auto get_const_arg = [&](const ArgRec& a, u64& out) -> bool {
            if (a.kind == 2) {
                out = a.imm;
                return true;
            }
            if (a.kind == 1 && a.ref >= base && a.ref < base + n && is_c[a.ref - base]) {
                out = c_val[a.ref - base];
                return true;
            }
            return false;
        };
        if (mb.kind == static_cast<u32>(BlockKind::CheckBit) && mb.term_value != ~0u) {
            u64 bit = 0;
            if (get_const_arg(fn.insts[mb.term_value].args[0], bit)) {
                mb.kind = static_cast<u32>(BlockKind::Jump);
                mb.succ[0] = mb.succ[(bit & 1u) ? 0 : 1];
                mb.succ[1] = 0;
                mb.term_value = ~0u;
            }
        } else if (mb.kind == static_cast<u32>(BlockKind::Cond) && mb.cond < 14) {
            bool known_nzcv = false;
            u32 nzcv = 0;
            for (u32 k = n; k-- > 0;) {
                const InstRec& i = fn.insts[base + k];
                if (i.opcode == O(Op::A64SetNZCVRaw)) {
                    u64 v = 0;
                    if (get_const_arg(i.args[0], v)) {
                        nzcv = static_cast<u32>(v) & 0xF0000000u;
                        known_nzcv = true;
                    }
                    break;
                }
                if (i.opcode == O(Op::A64SetNZCV)) {
                    if (i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + n) {
                        const InstRec& gi = fn.insts[i.args[0].ref];
                        if (gi.opcode == O(Op::GetNZCVFromOp) && gi.args[0].kind == 1 &&
                            gi.args[0].ref >= base && gi.args[0].ref < base + n) {
                            const InstRec& op = fn.insts[gi.args[0].ref];
                            const u16 oo = op.opcode;
                            if (oo == O(Op::Add32) || oo == O(Op::Sub32) || oo == O(Op::Add64) || oo == O(Op::Sub64)) {
                                u64 a0 = 0, a1 = 0, a2 = 0;
                                if (get_const_arg(op.args[0], a0) && get_const_arg(op.args[1], a1) &&
                                    get_const_arg(op.args[2], a2)) {
                                    const bool is64 = (oo == O(Op::Add64) || oo == O(Op::Sub64));
                                    const bool is_sub = (oo == O(Op::Sub32) || oo == O(Op::Sub64));
                                    const u64 b_op = is_sub ? ~a1 : a1;
                                    const u64 c_in = a2 & 1u;
                                    if (is64) {
                                        const u64 r = a0 + b_op + c_in;
                                        const bool cf = (r < a0) || (c_in != 0 && r == a0);
                                        const bool vf = (((~(a0 ^ b_op) & (a0 ^ r)) >> 63) & 1u) != 0;
                                        nzcv = (static_cast<u32>((r >> 63) & 1u) << 31) |
                                               (static_cast<u32>(r == 0) << 30) |
                                               (static_cast<u32>(cf) << 29) | (static_cast<u32>(vf) << 28);
                                    } else {
                                        const u32 a32 = static_cast<u32>(a0), b32 = static_cast<u32>(b_op);
                                        const u64 w = static_cast<u64>(a32) + static_cast<u64>(b32) + c_in;
                                        const u32 r = static_cast<u32>(w);
                                        const bool cf = ((w >> 32) & 1u) != 0;
                                        const bool vf = (((~(a32 ^ b32) & (a32 ^ r)) >> 31) & 1u) != 0;
                                        nzcv = (static_cast<u32>((r >> 31) & 1u) << 31) |
                                               (static_cast<u32>(r == 0) << 30) |
                                               (static_cast<u32>(cf) << 29) | (static_cast<u32>(vf) << 28);
                                    }
                                    known_nzcv = true;
                                }
                            } else if (oo == O(Op::And32) || oo == O(Op::And64)) {
                                u64 a0 = 0, a1 = 0;
                                if (get_const_arg(op.args[0], a0) && get_const_arg(op.args[1], a1)) {
                                    const bool is64 = (oo == O(Op::And64));
                                    const u64 r = is64 ? (a0 & a1) : static_cast<u64>(static_cast<u32>(a0 & a1));
                                    const u64 top = is64 ? (r >> 63) : (r >> 31);
                                    nzcv = (static_cast<u32>(top & 1u) << 31) | (static_cast<u32>(r == 0) << 30);
                                    known_nzcv = true;
                                }
                            }
                        }
                    }
                    break;
                }
            }
            if (known_nzcv) {
                const bool n_f = ((nzcv >> 31) & 1u) != 0, z_f = ((nzcv >> 30) & 1u) != 0,
                           c_f = ((nzcv >> 29) & 1u) != 0, v_f = ((nzcv >> 28) & 1u) != 0;
                bool holds = false;
                switch (mb.cond >> 1) {
                case 0: holds = z_f; break;
                case 1: holds = c_f; break;
                case 2: holds = n_f; break;
                case 3: holds = v_f; break;
                case 4: holds = c_f && !z_f; break;
                case 5: holds = n_f == v_f; break;
                case 6: holds = !z_f && (n_f == v_f); break;
                default: holds = true; break;
                }
                if ((mb.cond & 1u) != 0) holds = !holds;
                mb.kind = static_cast<u32>(BlockKind::Jump);
                mb.succ[0] = mb.succ[holds ? 0 : 1];
                mb.succ[1] = 0;
            }
        }
    }
}

// Pass 4: Intra-block algebraic simplification (bitwise mask/or chains, identity ops, associative add/sub) + bounded CSE.
bool IsPureCseOp(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64:
    case Op::And32: case Op::And64: case Op::Or32: case Op::Or64:
    case Op::Eor32: case Op::Eor64: case Op::AndNot32: case Op::AndNot64:
    case Op::Not32: case Op::Not64: case Op::Mul32: case Op::Mul64:
    case Op::LogicalShiftLeft32: case Op::LogicalShiftLeft64:
    case Op::LogicalShiftRight32: case Op::LogicalShiftRight64:
    case Op::ArithmeticShiftRight32: case Op::ArithmeticShiftRight64:
    case Op::RotateRight32: case Op::RotateRight64:
    case Op::LogicalShiftLeftMasked32: case Op::LogicalShiftLeftMasked64:
    case Op::LogicalShiftRightMasked32: case Op::LogicalShiftRightMasked64:
    case Op::ArithmeticShiftRightMasked32: case Op::ArithmeticShiftRightMasked64:
    case Op::RotateRightMasked32: case Op::RotateRightMasked64:
    case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong:
    case Op::ZeroExtendHalfToWord: case Op::ZeroExtendHalfToLong:
    case Op::ZeroExtendWordToLong: case Op::ZeroExtendLongToQuad:
    case Op::SignExtendByteToWord: case Op::SignExtendByteToLong:
    case Op::SignExtendHalfToWord: case Op::SignExtendHalfToLong:
    case Op::SignExtendWordToLong:
    case Op::LeastSignificantWord: case Op::LeastSignificantHalf: case Op::LeastSignificantByte:
    case Op::MostSignificantWord: case Op::MostSignificantBit:
    case Op::ByteReverseHalf: case Op::ByteReverseWord: case Op::ByteReverseDual:
    case Op::CountLeadingZeros32: case Op::CountLeadingZeros64:
    case Op::ExtractRegister32: case Op::ExtractRegister64:
    case Op::ReplicateBit32: case Op::ReplicateBit64:
    case Op::Pack2x32To1x64:
    case Op::MaxSigned32: case Op::MaxSigned64: case Op::MinSigned32: case Op::MinSigned64:
    case Op::MaxUnsigned32: case Op::MaxUnsigned64: case Op::MinUnsigned32: case Op::MinUnsigned64:
    case Op::IsZero32: case Op::IsZero64: case Op::TestBit:
    case Op::VectorGetElement8: case Op::VectorGetElement16:
    case Op::VectorGetElement32: case Op::VectorGetElement64:
    case Op::VectorBroadcast8: case Op::VectorBroadcast16:
    case Op::VectorBroadcast32: case Op::VectorBroadcast64:
    case Op::VectorBroadcastLower8: case Op::VectorBroadcastLower16: case Op::VectorBroadcastLower32:
    case Op::VectorBroadcastElement8: case Op::VectorBroadcastElement16:
    case Op::VectorBroadcastElement32: case Op::VectorBroadcastElement64:
    case Op::VectorBroadcastElementLower8: case Op::VectorBroadcastElementLower16: case Op::VectorBroadcastElementLower32:
    case Op::VectorZeroUpper: case Op::VectorNot:
    case Op::VectorAnd: case Op::VectorOr: case Op::VectorEor: case Op::VectorAndNot:
    case Op::VectorReverseElementsInLongGroups32:
    case Op::VectorInterleaveLower8: case Op::VectorInterleaveLower16:
    case Op::VectorInterleaveLower32: case Op::VectorInterleaveLower64:
    case Op::VectorInterleaveUpper8: case Op::VectorInterleaveUpper16:
    case Op::VectorInterleaveUpper32: case Op::VectorInterleaveUpper64:
    case Op::VectorDeinterleaveEven32: case Op::VectorDeinterleaveOdd32:
    case Op::VectorTranspose32: case Op::VectorTranspose64:
    case Op::VectorExtract: case Op::VectorExtractLower: case Op::VectorRotateWholeVectorRight:
    case Op::FPVectorAbs32: case Op::FPVectorAbs64: case Op::FPVectorNeg32: case Op::FPVectorNeg64:
    case Op::FPAbs32: case Op::FPAbs64: case Op::FPNeg32: case Op::FPNeg64:
        return true;
    default:
        return false;
    }
}

struct CseArgKey {
    u8 kind = 0;
    u64 val = 0;
    bool operator<(const CseArgKey& o) const { return kind != o.kind ? kind < o.kind : val < o.val; }
    bool operator==(const CseArgKey& o) const { return kind == o.kind && val == o.val; }
};

struct CseKey {
    u16 opcode = 0;
    u8 nargs = 0;
    CseArgKey args[4]{};
    bool operator==(const CseKey&) const = default;

    u32 Hash() const {
        u64 h = opcode;
        for (u8 a = 0; a < nargs; ++a) {
            h = (h ^ args[a].val) * 0x9E3779B97F4A7C15ull + args[a].kind;
        }
        return static_cast<u32>(h ^ (h >> 32));
    }
};

// The operand of which an operation reads only the bits that this truncation keeps, -1 if none
std::pair<int, Op> NarrowOperand(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64WriteMemory8: return {2, Op::LeastSignificantByte};
    case Op::A64WriteMemory16: return {2, Op::LeastSignificantHalf};
    case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong:
    case Op::SignExtendByteToWord: case Op::SignExtendByteToLong: return {0, Op::LeastSignificantByte};
    case Op::ZeroExtendHalfToWord: case Op::ZeroExtendHalfToLong:
    case Op::SignExtendHalfToWord: case Op::SignExtendHalfToLong: return {0, Op::LeastSignificantHalf};
    case Op::ZeroExtendWordToLong: case Op::SignExtendWordToLong: return {0, Op::LeastSignificantWord};
    default: return {-1, Op::Void};
    }
}

void SimplifyAlgebraic(FunctionIR& fn) {
    std::vector<bool> has_pseudo(fn.insts.size(), false);
    for (const InstRec& i : fn.insts) {
        if (IsPseudo(i.opcode) && i.args[0].kind == 1 && i.args[0].ref < has_pseudo.size()) {
            has_pseudo[i.args[0].ref] = true;
        }
    }

    // Keep only indices in the probe table. Earlier instructions are immutable
    // within this pass, so rebuild their canonical key only on a hash hit.
    struct Slot {
        u32 index = ~0u;
        u32 hash = 0;
    };
    std::vector<Slot> slots;
    std::vector<u32> fwd_ref;
    std::map<u32, u64> fwd_imm;  // values that turned out to be constants
    for (const BlockRec& b : fn.blocks) {
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;
        if (!n) continue;
        fwd_ref.assign(n, ~0u);
        fwd_imm.clear();
        slots.assign(std::bit_ceil(size_t{2} * n), Slot{});
        constexpr u32 kCseMaxDist = 64u;

        const auto resolve = [&](ArgRec& arg) {
            if (arg.kind != 1 || arg.ref < base || arg.ref >= base + n) return;
            u32 r = arg.ref;
            while (r >= base && r < base + n && fwd_ref[r - base] != ~0u) {
                r = fwd_ref[r - base];
            }
            arg.ref = r;
            if (const std::map<u32, u64>::iterator it = fwd_imm.find(r); it != fwd_imm.end()) {
                arg = ArgRec{};
                arg.kind = 2;
                arg.imm = it->second;
            }
        };

        const auto make_cse_key = [&](const InstRec& inst) -> CseKey {
            CseKey key;
            key.opcode = inst.opcode;
            key.nargs = static_cast<u8>(inst.nargs);
            for (int a = 0; a < inst.nargs && a < 4; ++a) {
                key.args[a].kind = inst.args[a].kind;
                key.args[a].val = inst.args[a].kind == 1 ? static_cast<u64>(inst.args[a].ref) : inst.args[a].imm;
            }
            const u16 op = inst.opcode;
            const bool comm =
                op == O(Op::And32) || op == O(Op::And64) || op == O(Op::Or32) || op == O(Op::Or64) ||
                op == O(Op::Eor32) || op == O(Op::Eor64) || op == O(Op::Mul32) || op == O(Op::Mul64) ||
                op == O(Op::VectorAnd) || op == O(Op::VectorOr) || op == O(Op::VectorEor) ||
                ((op == O(Op::Add32) || op == O(Op::Add64)) && inst.args[2].kind == 2 && inst.args[2].imm == 0);
            if (comm && key.nargs >= 2 && key.args[1] < key.args[0]) {
                std::swap(key.args[0], key.args[1]);
            }
            return key;
        };
        const auto find_slot = [&](const InstRec& inst) -> u32& {
            const CseKey key = make_cse_key(inst);
            const u32 hash = key.Hash();
            const size_t mask = slots.size() - 1;
            for (size_t pos = hash & mask; ; pos = (pos + 1) & mask) {
                Slot& slot = slots[pos];
                if (slot.index == ~0u) {
                    slot.hash = hash;
                    return slot.index;
                }
                if (slot.hash == hash && make_cse_key(fn.insts[slot.index]) == key) return slot.index;
            }
        };

        for (u32 k = 0; k < n; ++k) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (!IsPseudo(o)) {
                for (int a = 0; a < i.nargs; ++a) {
                    resolve(i.args[a]);
                }
            }
            if (has_pseudo[base + k]) {
                // Still record pure result so a later non-flag duplicate can reuse this value.
                if (IsPureCseOp(o)) {
                    find_slot(i) = base + k;
                }
                continue;
            }

            // A scalar guest write already zeroes the rest of the vector.
            // Let the emitter consume its scalar producer directly.
            if ((o == O(Op::A64SetQ) || o == O(Op::A64SetD) || o == O(Op::A64SetS)) &&
                i.args[1].kind == 1 && i.args[1].ref >= base && i.args[1].ref < base + k) {
                const InstRec& q = fn.insts[i.args[1].ref];
                if (q.opcode == O(Op::ZeroExtendLongToQuad) && q.args[0].kind == 1) {
                    i.args[1] = q.args[0];
                    i.opcode = o == O(Op::A64SetS) ? o : O(Op::A64SetD);
                    const InstRec& d = fn.insts[i.args[1].ref];
                    if (d.opcode == O(Op::ZeroExtendWordToLong) && d.args[0].kind == 1) {
                        i.opcode = O(Op::A64SetS);
                        i.args[1] = d.args[0];
                    }
                }
                continue;
            }

            // Lane 0 of a zero-extended scalar is the scalar (scalar FP results go through
            // ZeroExtendLongToQuad into SetD/SetS, and back out with VectorGetElement).
            if ((o == O(Op::VectorGetElement64) || o == O(Op::VectorGetElement32)) && i.args[0].kind == 1 &&
                i.args[1].kind == 2 && i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& q = fn.insts[i.args[0].ref];
                const auto in_block = [&](const ArgRec& a) { return a.kind == 1 && a.ref >= base && a.ref < base + k; };
                if (q.opcode == O(Op::ZeroExtendLongToQuad) && q.args[0].kind == 2) {
                    const u64 v = q.args[0].imm, lane = i.args[1].imm;
                    if (o == O(Op::VectorGetElement64)) fwd_imm[base + k] = lane == 0 ? v : 0;
                    else fwd_imm[base + k] = lane < 2 ? static_cast<u32>(v >> 32 * lane) : 0;
                    continue;
                }
                if (i.args[1].imm == 0 && q.opcode == O(Op::ZeroExtendLongToQuad) && in_block(q.args[0])) {
                    if (o == O(Op::VectorGetElement64)) {
                        fwd_ref[k] = q.args[0].ref;
                        continue;
                    }
                    const InstRec& w = fn.insts[q.args[0].ref];
                    if (w.opcode == O(Op::ZeroExtendWordToLong) && in_block(w.args[0])) {
                        fwd_ref[k] = w.args[0].ref;
                        continue;
                    }
                }
            }

            const bool is_w = (i.type & kU64) != 0;
            const u64 full_mask = is_w ? ~u64{0} : 0xFFFFFFFFull;

            // Identity ops: x + 0, x - 0, x | 0, x ^ 0, x & ~0, x & x, x | x, shift/ror by 0
            if ((o == O(Op::Add32) || o == O(Op::Add64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                i.args[2].kind == 2 && i.args[2].imm == 0 && (i.args[1].imm & full_mask) == 0) {
                fwd_ref[k] = i.args[0].ref;
                continue;
            }
            if ((o == O(Op::Sub32) || o == O(Op::Sub64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                i.args[2].kind == 2 && i.args[2].imm == 1 && (i.args[1].imm & full_mask) == 0) {
                fwd_ref[k] = i.args[0].ref;
                continue;
            }
            if ((o == O(Op::Or32) || o == O(Op::Or64) || o == O(Op::Eor32) || o == O(Op::Eor64)) &&
                i.args[0].kind == 1 && i.args[1].kind == 2 && (i.args[1].imm & full_mask) == 0) {
                fwd_ref[k] = i.args[0].ref;
                continue;
            }
            if ((o == O(Op::And32) || o == O(Op::And64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                (i.args[1].imm & full_mask) == full_mask) {
                fwd_ref[k] = i.args[0].ref;
                continue;
            }
            if ((o == O(Op::And32) || o == O(Op::And64) || o == O(Op::Or32) || o == O(Op::Or64)) &&
                i.args[0].kind == 1 && i.args[1].kind == 1 && i.args[0].ref == i.args[1].ref) {
                fwd_ref[k] = i.args[0].ref;
                continue;
            }
            if ((o == O(Op::LogicalShiftLeft32) || o == O(Op::LogicalShiftLeft64) ||
                 o == O(Op::LogicalShiftRight32) || o == O(Op::LogicalShiftRight64) ||
                 o == O(Op::ArithmeticShiftRight32) || o == O(Op::ArithmeticShiftRight64) ||
                 o == O(Op::RotateRight32) || o == O(Op::RotateRight64)) &&
                i.args[0].kind == 1 && i.args[1].kind == 2 && (i.args[1].imm & 0xFFu) == 0) {
                fwd_ref[k] = i.args[0].ref;
                continue;
            }
            // What reads only the low bits of a value needs no truncated copy of it
            if (const auto [arg, truncate] = NarrowOperand(o); arg >= 0 && i.args[arg].kind == 1 && i.args[arg].ref >= base &&
                                                               i.args[arg].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[arg].ref];
                if (prev.opcode == O(truncate) && prev.args[0].kind == 1) i.args[arg].ref = prev.args[0].ref;
            }
            // Redundant zero-extend and truncate-of-zero-extend
            if (i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[0].ref];
                const u16 po = prev.opcode;
                if (o == O(Op::ZeroExtendWordToLong) &&
                    (po == O(Op::ZeroExtendWordToLong) || po == O(Op::ZeroExtendHalfToLong) ||
                     po == O(Op::ZeroExtendByteToLong))) {
                    fwd_ref[k] = i.args[0].ref;
                    continue;
                }
                if (o == O(Op::ZeroExtendHalfToLong) &&
                    (po == O(Op::ZeroExtendHalfToLong) || po == O(Op::ZeroExtendByteToLong))) {
                    fwd_ref[k] = i.args[0].ref;
                    continue;
                }
                if (o == O(Op::ZeroExtendByteToLong) && po == O(Op::ZeroExtendByteToLong)) {
                    fwd_ref[k] = i.args[0].ref;
                    continue;
                }
                if (o == O(Op::ZeroExtendHalfToWord) &&
                    (po == O(Op::ZeroExtendHalfToWord) || po == O(Op::ZeroExtendByteToWord))) {
                    fwd_ref[k] = i.args[0].ref;
                    continue;
                }
                if (o == O(Op::ZeroExtendByteToWord) && po == O(Op::ZeroExtendByteToWord)) {
                    fwd_ref[k] = i.args[0].ref;
                    continue;
                }
                if (o == O(Op::LeastSignificantWord) && po == O(Op::ZeroExtendWordToLong) &&
                    prev.args[0].kind == 1 && prev.args[0].ref >= base && prev.args[0].ref < base + k &&
                    (fn.insts[prev.args[0].ref].type & kU32) != 0) {
                    fwd_ref[k] = prev.args[0].ref;
                    continue;
                }
            }
            // Associative Add/Sub immediate folding: (x +/- C1) +/- C2 -> x + (delta)
            if ((o == O(Op::Add32) || o == O(Op::Add64) || o == O(Op::Sub32) || o == O(Op::Sub64)) &&
                i.args[0].kind == 1 && i.args[1].kind == 2 && i.args[2].kind == 2 &&
                i.args[0].ref >= base && i.args[0].ref < base + k) {
                const bool cur_sub = (o == O(Op::Sub32) || o == O(Op::Sub64));
                const bool cur_neutral = cur_sub ? (i.args[2].imm == 1) : (i.args[2].imm == 0);
                if (cur_neutral) {
                    const InstRec& prev = fn.insts[i.args[0].ref];
                    const u16 po = prev.opcode;
                    const bool prev_same_w = is_w ? (po == O(Op::Add64) || po == O(Op::Sub64))
                                                  : (po == O(Op::Add32) || po == O(Op::Sub32));
                    if (prev_same_w && prev.args[0].kind == 1 && prev.args[1].kind == 2 && prev.args[2].kind == 2) {
                        const bool prev_sub = (po == O(Op::Sub32) || po == O(Op::Sub64));
                        const bool prev_neutral = prev_sub ? (prev.args[2].imm == 1) : (prev.args[2].imm == 0);
                        if (prev_neutral) {
                            const u64 c1 = prev_sub ? (u64{0} - prev.args[1].imm) : prev.args[1].imm;
                            const u64 c2 = cur_sub ? (u64{0} - i.args[1].imm) : i.args[1].imm;
                            const u64 combined = (c1 + c2) & full_mask;
                            if (combined == 0) {
                                fwd_ref[k] = prev.args[0].ref;
                                continue;
                            }
                            i.opcode = is_w ? O(Op::Add64) : O(Op::Add32);
                            i.args[0] = prev.args[0];
                            i.args[1].kind = 2;
                            i.args[1].imm = combined;
                            i.args[2].kind = 2;
                            i.args[2].imm = 0;
                        }
                    }
                }
            }

            // Bitwise chains: (x & M1) & M2 -> x & (M1 & M2); ((x | C1) & M2) when (C1 & M2)==0 -> x & M2
            if ((o == O(Op::And32) || o == O(Op::And64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[0].ref];
                const u64 m2 = i.args[1].imm & full_mask;
                if (prev.opcode == o && prev.args[0].kind == 1 && prev.args[1].kind == 2) {
                    const u64 m1 = prev.args[1].imm & full_mask;
                    if ((m1 & m2) == m1) {
                        fwd_ref[k] = i.args[0].ref;  // already masked by m1 <= m2
                        continue;
                    }
                    i.args[0] = prev.args[0];
                    i.args[1].imm = m1 & m2;
                } else {
                    const u16 or_op = is_w ? O(Op::Or64) : O(Op::Or32);
                    if (prev.opcode == or_op && prev.args[0].kind == 1 && prev.args[1].kind == 2) {
                        const u64 c1 = prev.args[1].imm & full_mask;
                        if ((c1 & m2) == 0) {
                            // ((x | C1) & M2) == (x & M2)
                            const u32 x_ref = prev.args[0].ref;
                            if (x_ref >= base && x_ref < base + k && fn.insts[x_ref].opcode == o &&
                                fn.insts[x_ref].args[1].kind == 2 &&
                                ((fn.insts[x_ref].args[1].imm & full_mask) & m2) == (fn.insts[x_ref].args[1].imm & full_mask)) {
                                fwd_ref[k] = x_ref;
                                continue;
                            }
                            i.args[0] = prev.args[0];
                        }
                    }
                }
            }
            // LSL and LSR arrive as a rotation and the mask of the bits that stay
            if ((o == O(Op::And32) || o == O(Op::And64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[0].ref];
                const u64 bits = is_w ? 64 : 32, m = i.args[1].imm & full_mask;
                const u64 right = prev.args[1].imm & 0xFFu;
                if (prev.opcode == (is_w ? O(Op::RotateRight64) : O(Op::RotateRight32)) && prev.args[0].kind == 1 &&
                    prev.args[1].kind == 2 && right > 0 && right < bits) {
                    const bool to_right = m == full_mask >> right, to_left = m == (full_mask & ~(full_mask >> right));
                    if (to_right || to_left) {
                        i.opcode = to_right ? (is_w ? O(Op::LogicalShiftRight64) : O(Op::LogicalShiftRight32))
                                            : (is_w ? O(Op::LogicalShiftLeft64) : O(Op::LogicalShiftLeft32));
                        i.args[0] = prev.args[0];
                        i.args[1].imm = to_right ? right : bits - right;
                    }
                }
            }
            if ((o == O(Op::Or32) || o == O(Op::Or64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[0].ref];
                const u64 c2 = i.args[1].imm & full_mask;
                if (prev.opcode == o && prev.args[0].kind == 1 && prev.args[1].kind == 2) {
                    const u64 c1 = prev.args[1].imm & full_mask;
                    if ((c1 | c2) == c1) {
                        fwd_ref[k] = i.args[0].ref;
                        continue;
                    }
                    i.args[0] = prev.args[0];
                    i.args[1].imm = c1 | c2;
                }
            }

            // Vector bitwise simplifications: x & ~m -> VectorAndNot(x, m), ~(~m) -> m
            if (o == O(Op::VectorNot) && i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[0].ref];
                if (prev.opcode == O(Op::VectorNot) && prev.args[0].kind == 1) {
                    fwd_ref[k] = prev.args[0].ref;
                    continue;
                }
            }
            if (o == O(Op::VectorAnd)) {
                if (i.args[1].kind == 1 && i.args[1].ref >= base && i.args[1].ref < base + k &&
                    fn.insts[i.args[1].ref].opcode == O(Op::VectorNot) && fn.insts[i.args[1].ref].args[0].kind == 1) {
                    i.opcode = O(Op::VectorAndNot);
                    i.args[1] = fn.insts[i.args[1].ref].args[0];
                } else if (i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + k &&
                           fn.insts[i.args[0].ref].opcode == O(Op::VectorNot) && fn.insts[i.args[0].ref].args[0].kind == 1) {
                    const ArgRec x = i.args[1];
                    i.opcode = O(Op::VectorAndNot);
                    i.args[1] = fn.insts[i.args[0].ref].args[0];
                    i.args[0] = x;
                }
            } else if (o == O(Op::VectorAndNot) && i.args[1].kind == 1 && i.args[1].ref >= base && i.args[1].ref < base + k &&
                       fn.insts[i.args[1].ref].opcode == O(Op::VectorNot) && fn.insts[i.args[1].ref].args[0].kind == 1) {
                i.opcode = O(Op::VectorAnd);
                i.args[1] = fn.insts[i.args[1].ref].args[0];
            }

            // Bounded intra-block CSE for pure expressions (always reuse VectorGetElement across the block;
            // cap distance for general scalar ops to avoid increasing register pressure in huge blocks).
            if (IsPureCseOp(i.opcode)) {
                u32& prior = find_slot(i);
                const bool is_lane = i.opcode == O(Op::VectorGetElement32) || i.opcode == O(Op::VectorGetElement64);
                if (prior != ~0u && (is_lane || base + k - prior <= kCseMaxDist)) {
                    fwd_ref[k] = prior;
                } else {
                    prior = base + k;
                }
            }
        }
    }
}

int ExclusiveLoadBytes(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64ExclusiveReadMemory8: return 1;
    case Op::A64ExclusiveReadMemory16: return 2;
    case Op::A64ExclusiveReadMemory32: return 4;
    case Op::A64ExclusiveReadMemory64: return 8;
    default: return 0;
    }
}

int ExclusiveStoreBytes(u16 o) {
    switch (static_cast<Op>(o)) {
    case Op::A64ExclusiveWriteMemory8: return 1;
    case Op::A64ExclusiveWriteMemory16: return 2;
    case Op::A64ExclusiveWriteMemory32: return 4;
    case Op::A64ExclusiveWriteMemory64: return 8;
    default: return 0;
    }
}

// Does something read guest memory between an exclusive load and its store, other than the frame of the function?
// The store may then depend on more than the word it replaces (the next entry of a lock-free list), so comparing
// that word does not tell whether another core stored there in the meantime.
bool ReadsWhileReserved(const FunctionIR& fn) {
    constexpr u64 kOtherRegisters = u64{1} << 31;  // the vector registers, as one
    struct State {
        bool open = false, read = false;
        u64 from_load = 0;  // registers whose value comes from the exclusive load
        bool x29_other = false;  // X29 may not be the frame pointer (code built without one uses it for anything)
        bool operator==(const State&) const = default;
    };
    if (std::none_of(fn.insts.begin(), fn.insts.end(), [](const InstRec& i) { return ExclusiveLoadBytes(i.opcode) != 0; })) return false;
    const size_t nb = fn.blocks.size();
    std::vector<std::vector<size_t>> succs, preds;
    std::vector<bool> reachable;
    BuildCFG(fn, succs, preds, reachable);
    std::vector<State> in(nb);
    in[0].x29_other = true;
    std::vector<bool> from_load(fn.insts.size()), frame(fn.insts.size());
    std::vector<size_t> work;
    for (size_t bi = nb; bi-- > 0;) {
        if (reachable[bi]) work.push_back(bi);
    }
    while (!work.empty()) {
        const size_t bi = work.back();
        work.pop_back();
        State s = in[bi];
        const BlockRec& b = fn.blocks[bi];
        for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
            const InstRec& i = fn.insts[g];
            const u16 o = i.opcode;
            const auto any = [&](const std::vector<bool>& set) {
                for (int a = 0; a < i.nargs; ++a) {
                    if (i.args[a].kind == 1 && set[i.args[a].ref]) return true;
                }
                return false;
            };
            const auto address = [&](const std::vector<bool>& set) { return i.args[1].kind == 1 && set[i.args[1].ref]; };
            const int reg = GuestGprOf(i), vec = GuestQOf(i);
            bool loaded = any(from_load);
            frame[g] = false;
            if (reg >= 0 || vec >= 0) {
                const u64 bit = reg == 31 ? 0 : reg >= 0 ? u64{1} << reg : kOtherRegisters;
                if (IsGuestGprWrite(o)) {
                    s.from_load = loaded ? s.from_load | bit : s.from_load & ~bit;
                    if (reg == 29) s.x29_other = !address(frame);
                } else if (IsGuestQWrite(o)) {
                    s.from_load |= loaded ? bit : 0;
                } else {
                    loaded = (s.from_load & bit) != 0;
                    frame[g] = (reg == 31 || (reg == 29 && !s.x29_other)) && !loaded;
                }
            } else if (ExclusiveLoadBytes(o) || o == O(Op::A64ExclusiveReadMemory128)) {
                s = {.open = true, .x29_other = s.x29_other};
                loaded = true;
            } else if (ExclusiveStoreBytes(o) || o == O(Op::A64ExclusiveWriteMemory128)) {
                if (s.open && s.read) return true;
                s = {.x29_other = s.x29_other};
                loaded = false;
            } else if (o == O(Op::A64ClearExclusive)) {
                s = {.x29_other = s.x29_other};
            } else if (o == O(Op::A64ReadMemory8) || o == O(Op::A64ReadMemory16) || o == O(Op::A64ReadMemory32) ||
                       o == O(Op::A64ReadMemory64) || o == O(Op::A64ReadMemory128)) {
                if (address(from_load) || !address(frame)) s.read = s.open;
            } else if (MayBarrier(o) && o != O(Op::A64DataMemoryBarrier) && o != O(Op::A64DataSynchronizationBarrier) &&
                       o != O(Op::A64InstructionSynchronizationBarrier)) {
                s.read = s.open;
            } else if (o == O(Op::Add64) || o == O(Op::Sub64)) {
                frame[g] = address(frame) || (i.args[0].kind == 1 && frame[i.args[0].ref]);
            }
            from_load[g] = loaded;
        }
        const BlockKind kind = static_cast<BlockKind>(b.kind);
        if (kind == BlockKind::Call || kind == BlockKind::CallIndirect) s.read = s.open;
        if (!s.open) s = {.x29_other = s.x29_other};
        for (size_t next : succs[bi]) {
            const State merged{in[next].open || s.open, in[next].read || s.read, in[next].from_load | s.from_load,
                               in[next].x29_other || s.x29_other};
            if (merged == in[next]) continue;
            in[next] = merged;
            work.push_back(next);
        }
    }
    return false;
}

// Pairs each exclusive store with the loads that reach it, when all of them reserve its address: it then
// takes the expected value from a register (argument 0) and does not compare the address. A reservation is
// written to the guest state only where something else reads it: another exclusive store, a call, an exit.
void PairExclusives(FunctionIR& fn) {
    if (std::none_of(fn.insts.begin(), fn.insts.end(), [](const InstRec& i) { return ExclusiveLoadBytes(i.opcode) != 0; })) return;
    const size_t nb = fn.blocks.size();
    std::vector<std::vector<size_t>> succs, preds;
    std::vector<bool> reachable;
    BuildCFG(fn, succs, preds, reachable);

    // What is known of the open reservation: the registers with its address, those with its value
    struct Monitor {
        u32 address = 0, value = 0;
        int bytes = 0;  // 0: nothing known
        bool operator==(const Monitor&) const = default;
    };
    static constexpr u32 kNone = ~0u;
    static constexpr Monitor kAny{~0u, ~0u, -1};
    struct Pair {
        u32 store, value;  // value: kNone if it is in a register on entry
    };
    struct Block {
        Monitor out;
        std::vector<Pair> pairs;
        std::vector<u32> hidden;      // loads whose reservation the state does not need
        bool entry_used = false;      // the state needs the reservation open on entry...
        bool entry_passes = false;    // ... or it is still open at the end
        u32 last = kNone;             // the load whose reservation is open at the end
        bool last_used = false;
    };
    const auto walk = [&](size_t bi, const Monitor& in) {
        const BlockRec& b = fn.blocks[bi];
        Block r;
        Monitor m = in;
        std::array<u32, 31> holds;  // the value in each register
        holds.fill(kNone);
        std::vector<u32> addresses, values;
        const auto has = [](const std::vector<u32>& refs, const ArgRec& a) {
            return a.kind == 1 && std::find(refs.begin(), refs.end(), a.ref) != refs.end();
        };
        bool from_entry = true;
        const auto close = [&](bool used) {
            if (from_entry) r.entry_used |= used;
            else if (r.last != kNone && !used && !r.last_used) r.hidden.push_back(r.last);
            from_entry = false;
            r.last = kNone;
            r.last_used = false;
            m = {};
        };
        for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
            const InstRec& i = fn.insts[g];
            const u16 o = i.opcode;
            const int reg = GuestGprOf(i);
            if (reg >= 0 && reg < 31) {
                const u32 bit = 1u << reg;
                if (!IsGuestGprWrite(o)) {
                    if (holds[reg] == kNone) holds[reg] = g;
                    if ((m.address & bit) && o == O(Op::A64GetX)) addresses.push_back(g);
                    if ((m.value & bit) && (o == O(Op::A64GetX) || m.bytes <= 4)) values.push_back(g);
                } else {
                    holds[reg] = i.args[1].kind == 1 ? i.args[1].ref : kNone;
                    m.address = (m.address & ~bit) | (o == O(Op::A64SetX) && has(addresses, i.args[1]) ? bit : 0);
                    m.value = (m.value & ~bit) | (has(values, i.args[1]) ? bit : 0);
                }
            } else if ((o == O(Op::ZeroExtendByteToWord) || o == O(Op::ZeroExtendHalfToWord) || o == O(Op::ZeroExtendWordToLong) ||
                        o == O(Op::ZeroExtendByteToLong) || o == O(Op::ZeroExtendHalfToLong)) && has(values, i.args[0]) &&
                       m.bytes <= (o == O(Op::ZeroExtendWordToLong) ? 4 : o == O(Op::ZeroExtendHalfToWord) || o == O(Op::ZeroExtendHalfToLong) ? 2 : 1)) {
                values.push_back(g);
            } else if (const int load = ExclusiveLoadBytes(o)) {
                close(false);
                addresses.clear(), values.assign(1, g);
                r.last = g;
                m.bytes = load;
                if (i.args[1].kind == 1) {
                    addresses.push_back(i.args[1].ref);
                    for (int x = 0; x < 31; ++x) m.address |= holds[x] == i.args[1].ref ? 1u << x : 0;
                }
            } else if (const int store = ExclusiveStoreBytes(o)) {
                const bool pair = m.bytes > 0 && store <= m.bytes && has(addresses, i.args[1]) && (!values.empty() || from_entry);
                if (pair) r.pairs.push_back({g, values.empty() ? kNone : values.front()});
                close(!pair);
            } else if (o == O(Op::A64ClearExclusive) || o == O(Op::A64ExclusiveReadMemory128)) {
                close(false);
            } else if (o == O(Op::A64ExclusiveWriteMemory128) || MayBarrier(o)) {
                close(true);
            }
        }
        r.entry_passes = from_entry;
        const BlockKind kind = static_cast<BlockKind>(b.kind);
        if (kind != BlockKind::Jump && kind != BlockKind::Cond && kind != BlockKind::CheckBit) {
            (from_entry ? r.entry_used : r.last_used) = true;
            m = {};
        }
        r.out = m.bytes > 0 && m.address && m.value ? m : Monitor{};
        return r;
    };

    std::vector<Monitor> in(nb, kAny);
    std::vector<Block> blocks(nb);
    for (size_t bi = 0; bi < nb; ++bi) blocks[bi].out = kAny;
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            Monitor meet = bi ? kAny : Monitor{};
            for (size_t p : preds[bi]) {
                const Monitor& out = blocks[p].out;
                if (!bi || !reachable[p] || out == kAny) continue;
                if (meet == kAny) meet = out;
                else meet = {meet.address & out.address, meet.value & out.value, meet.bytes == out.bytes ? out.bytes : 0};
            }
            if (meet == kAny) continue;  // no predecessor yet
            if (!meet.address || !meet.value || !meet.bytes) meet = {};
            if (meet == in[bi]) continue;
            in[bi] = meet;
            blocks[bi] = walk(bi, meet);
            changed = true;
        }
    }

    // Where the state is read: live on entry, for the blocks whose registers do not describe the reservation
    std::vector<bool> live(nb, false);
    const auto needed_after = [&](size_t bi) {
        return std::any_of(succs[bi].begin(), succs[bi].end(), [&](size_t s) { return in[s].bytes <= 0 && live[s]; });
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = nb; bi-- > 0;) {
            if (!reachable[bi] || live[bi] || !(blocks[bi].entry_used || (blocks[bi].entry_passes && needed_after(bi)))) continue;
            live[bi] = changed = true;
        }
    }

    // The registers are read on entry, before the instructions of the block
    std::vector<InstRec> insts;
    insts.reserve(fn.insts.size() + 8);
    std::vector<u32> remap(fn.insts.size(), 0);
    for (size_t bi = 0; bi < nb; ++bi) {
        BlockRec& b = fn.blocks[bi];
        const Block& r = blocks[bi];
        const u32 first = static_cast<u32>(insts.size());
        const auto get = [&](u32 mask) {
            InstRec i;
            i.opcode = O(Op::A64GetX);
            i.type = kU64;
            i.nargs = 1;
            i.args[0].kind = 2;
            i.args[0].imm = static_cast<u64>(std::countr_zero(mask));
            insts.push_back(i);
            return static_cast<u32>(insts.size() - 1);
        };
        const auto ref = [](u32 at) {
            ArgRec a;
            a.kind = 1;
            a.type = kU64;
            a.ref = at;
            return a;
        };
        u32 value = kNone;
        const bool known = reachable[bi] && in[bi].bytes > 0;
        if (known) {
            const bool from_register = std::any_of(r.pairs.begin(), r.pairs.end(), [](const Pair& p) { return p.value == kNone; });
            if (live[bi] || from_register) value = get(in[bi].value);
            if (live[bi]) {
                const u32 address = get(in[bi].address);
                InstRec i;
                i.opcode = O(Op::A64ClearExclusive);
                i.nargs = 3;
                i.args[0] = ref(address);
                i.args[1] = ref(value);
                i.args[2].kind = 2;
                i.args[2].imm = static_cast<u64>(in[bi].bytes);
                insts.push_back(i);
            }
            b.monitor = {static_cast<u8>(std::countr_zero(in[bi].address)), static_cast<u8>(std::countr_zero(in[bi].value)), static_cast<u8>(in[bi].bytes)};
            b.independent_inputs = false;
        }
        for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
            remap[g] = static_cast<u32>(insts.size());
            insts.push_back(fn.insts[g]);
            for (int a = 0; a < insts.back().nargs; ++a) {
                if (ArgRec& arg = insts.back().args[a]; arg.kind == 1) arg.ref = remap[arg.ref];
            }
        }
        if (reachable[bi]) {
            for (const Pair& p : r.pairs) insts[remap[p.store]].args[0] = ref(p.value == kNone ? value : remap[p.value]);
            for (u32 load : r.hidden) insts[remap[load]].flags |= InstMonitorHidden;
            if (r.last != kNone && !r.last_used && !needed_after(bi)) insts[remap[r.last]].flags |= InstMonitorHidden;
        }
        if (b.term_value != ~0u) b.term_value = remap[b.term_value];
        b.first_inst = first;
        b.num_insts = static_cast<u32>(insts.size()) - first;
    }
    fn.insts = std::move(insts);
}

// A block that uses the flags of its only predecessor gets a copy of the comparison, when registers still hold
// what it compared, and the predecessor no longer has to save the flags for it. A condition becomes a compare
// and a branch: `cmp` and two branches. Flags on their way to one successor of the block are saved there only:
// the exit of a loop that compares two strings.
class CompareCopies {
public:
    explicit CompareCopies(FunctionIR& f) : fn(f) {}

    void Run() {
        std::vector<std::vector<size_t>> succs, preds;
        std::vector<bool> reachable;
        BuildCFG(fn, succs, preds, reachable);
        std::vector<bool> header, member;
        NxCpu::Aot::Cfg::MarkLoops(succs, preds, header, member);
        for (int round = 0; round < 8; ++round) {  // a copy can be copied again further down
            std::vector<std::vector<InstRec>> added(fn.blocks.size());
            bool any = false;
            const std::vector<bool> live = FlagsLiveIn(succs);
            for (size_t bi = 1; bi < fn.blocks.size(); ++bi) {
                const BlockRec& b = fn.blocks[bi];
                if (!reachable[bi] || preds[bi].size() != 1 || preds[bi][0] == bi) continue;
                const FlagUse use = Use(b);
                bool split = false;  // one way out does not need the flags, but for the poll of a loop
                if (use == FlagUse::None && (b.kind == static_cast<u32>(BlockKind::CheckBit) || b.kind == static_cast<u32>(BlockKind::Jump))) {
                    for (size_t next : succs[bi]) split |= !live[next] && (b.kind == static_cast<u32>(BlockKind::CheckBit) || header[next]);
                }
                if (use != FlagUse::Read && !split) continue;
                added[bi] = Copy(fn.blocks[preds[bi][0]]);
                if (use != FlagUse::Read && Overwrites(b, added[bi])) added[bi].clear();
                any |= !added[bi].empty();
            }
            if (!any) return;
            Insert(added);
        }
    }

private:
    static constexpr u32 kNone = ~0u;

    static bool IsCompare(const InstRec& i) {
        switch (static_cast<Op>(i.opcode)) {
        case Op::Sub32: case Op::Sub64: return i.args[2].kind == 2 && i.args[2].imm == 1;
        case Op::Add32: case Op::Add64: return i.args[2].kind == 2 && i.args[2].imm == 0;
        case Op::And32: case Op::And64:
        case Op::Or32: case Op::Or64:
        case Op::Eor32: case Op::Eor64:
        case Op::AndNot32: case Op::AndNot64:
            return true;
        case Op::FPCompare32: case Op::FPCompare64: return true;
        default: return false;
        }
    }

    enum class FlagUse : u8 { None, Read, Write, Other };

    // What b does first with the flags it is entered with
    FlagUse Use(const BlockRec& b) const {
        for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
            const InstRec& i = fn.insts[g];
            switch (static_cast<Op>(i.opcode)) {
            case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV:
                if (i.args[0].imm < 14) return FlagUse::Read;
                break;
            case Op::A64SetNZCV: case Op::A64SetNZCVRaw:
                return FlagUse::Write;
            case Op::A64GetNZCVRaw: case Op::A64GetCFlag:
                return FlagUse::Other;
            default:
                if (MayBarrier(i.opcode)) return FlagUse::Other;
                break;
            }
        }
        return b.kind == static_cast<u32>(BlockKind::Cond) && b.cond < 14 ? FlagUse::Read : FlagUse::None;
    }

    // Without the polls of the loops
    std::vector<bool> FlagsLiveIn(const std::vector<std::vector<size_t>>& succs) const {
        std::vector<bool> live(fn.blocks.size());
        std::vector<FlagUse> use;
        for (const BlockRec& b : fn.blocks) use.push_back(Use(b));
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t bi = live.size(); bi-- > 0;) {
                if (live[bi] || use[bi] == FlagUse::Write) continue;
                const BlockKind kind = static_cast<BlockKind>(fn.blocks[bi].kind);
                bool in = use[bi] != FlagUse::None || (kind != BlockKind::Jump && kind != BlockKind::Cond && kind != BlockKind::CheckBit);
                for (size_t next : succs[bi]) in = in || live[next];
                if (in) live[bi] = changed = true;
            }
        }
        return live;
    }

    // b writes a register that the copy of the comparison reads: the old value would need a register of its own
    bool Overwrites(const BlockRec& b, const std::vector<InstRec>& copy) const {
        u32 gpr = 0, vec = 0;
        for (const InstRec& i : copy) {
            if (const int r = GuestGprOf(i); r >= 0) gpr |= 1u << r;
            if (const int q = GuestQOf(i); q >= 0) vec |= 1u << q;
        }
        for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
            const InstRec& i = fn.insts[g];
            if (IsGuestGprWrite(i.opcode) && (gpr >> GuestGprOf(i) & 1)) return true;
            if (IsGuestQWrite(i.opcode) && (vec >> GuestQOf(i) & 1)) return true;
        }
        return false;
    }

    // The comparison that sets the flags at the end of b, with its operands read from the registers again
    std::vector<InstRec> Copy(const BlockRec& b) const {
        const BlockKind kind = static_cast<BlockKind>(b.kind);
        if (kind != BlockKind::Jump && kind != BlockKind::Cond && kind != BlockKind::CheckBit) return {};  // not after a call
        std::array<u32, 32> gpr, vec;  // the value in each register, and by which instruction
        std::array<u16, 32> gpr_by{}, vec_by{};
        gpr.fill(kNone), vec.fill(kNone);
        u32 set = kNone;
        for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
            const InstRec& i = fn.insts[g];
            if (MayBarrier(i.opcode)) return {};
            if (i.opcode == O(Op::A64SetNZCV) || i.opcode == O(Op::A64SetNZCVRaw)) set = g;
            const int r = GuestGprOf(i), q = GuestQOf(i);
            if (r < 0 && q < 0) continue;
            std::array<u32, 32>& holds = r >= 0 ? gpr : vec;
            std::array<u16, 32>& by = r >= 0 ? gpr_by : vec_by;
            const int at = r >= 0 ? r : q;
            if (IsGuestGprWrite(i.opcode) || IsGuestQWrite(i.opcode)) {
                const ArgRec& v = i.args[i.opcode == O(Op::A64SetSP) ? 0 : 1];
                holds[at] = v.kind == 1 ? v.ref : kNone;
                by[at] = i.opcode;
            } else if (holds[at] == kNone && by[at] == 0) {
                holds[at] = g;
                by[at] = i.opcode;
            }
        }
        if (set == kNone || fn.insts[set].opcode != O(Op::A64SetNZCV) || fn.insts[set].args[0].kind != 1) return {};
        const InstRec& flags = fn.insts[fn.insts[set].args[0].ref];
        const bool pseudo = flags.opcode == O(Op::GetNZCVFromOp);
        if (pseudo && flags.args[0].kind != 1) return {};
        const InstRec& compare = pseudo ? fn.insts[flags.args[0].ref] : flags;
        if (!IsCompare(compare) || (compare.opcode == O(Op::FPCompare32) || compare.opcode == O(Op::FPCompare64)) == pseudo) return {};

        std::vector<InstRec> out;  // references: positions in it
        const auto add = [&out](Op o, u16 type, std::initializer_list<ArgRec> args) {
            InstRec& i = out.emplace_back();
            i.opcode = O(o);
            i.type = type;
            i.nargs = static_cast<u8>(args.size());
            std::copy(args.begin(), args.end(), i.args);
            ArgRec a;
            a.kind = 1;
            a.type = type;
            a.ref = static_cast<u32>(out.size() - 1);
            return a;
        };
        const auto imm = [](u64 v) {
            ArgRec a;
            a.kind = 2;
            a.imm = v;
            return a;
        };
        const bool wide = (compare.type & kU64) || compare.opcode == O(Op::FPCompare64);
        const auto read = [&](const ArgRec& from_raw) -> std::optional<ArgRec> {
            ArgRec from = from_raw;
            if (from.kind != 1) return from;
            const auto match_gpr = [&](u32 ref, bool allow_zext_w) -> std::optional<ArgRec> {
                for (int r = 0; r < 32; ++r) {
                    if (gpr[r] != ref || (r == 31 && !wide)) continue;
                    if (wide && (gpr_by[r] == O(Op::A64SetW) || gpr_by[r] == O(Op::A64GetW))) {
                        if (!allow_zext_w || gpr_by[r] != O(Op::A64SetW)) continue;
                    }
                    if (r == 31) return add(Op::A64GetSP, kU64, {});
                    return add(wide ? Op::A64GetX : Op::A64GetW, wide ? kU64 : kU32, {imm(static_cast<u64>(r))});
                }
                return std::nullopt;
            };
            if (const std::optional<ArgRec> direct = match_gpr(from.ref, false)) return direct;
            const InstRec& v = fn.insts[from.ref];
            if (!wide && v.opcode == O(Op::LeastSignificantWord) && v.args[0].kind == 1) {
                if (const std::optional<ArgRec> unwrapped = match_gpr(v.args[0].ref, false)) return unwrapped;
            } else if (wide && v.opcode == O(Op::ZeroExtendWordToLong) && v.args[0].kind == 1) {
                if (const std::optional<ArgRec> unwrapped = match_gpr(v.args[0].ref, true)) return unwrapped;
            }
            // A scalar: the low element of a vector register, or the value written to it as one
            const bool element = (v.opcode == O(Op::VectorGetElement32) || v.opcode == O(Op::VectorGetElement64)) &&
                                 v.args[0].kind == 1 && v.args[1].imm == 0;
            for (int q = 0; q < 32; ++q) {
                const bool scalar = vec_by[q] == O(Op::A64SetS) || vec_by[q] == O(Op::A64SetD);
                if (vec[q] == kNone || !((vec[q] == from.ref && scalar) || (element && vec[q] == v.args[0].ref))) continue;
                const ArgRec whole = add(wide ? Op::A64GetD : Op::A64GetS, kU128, {imm(static_cast<u64>(q))});
                return add(wide ? Op::VectorGetElement64 : Op::VectorGetElement32, wide ? kU64 : kU32, {whole, imm(0)});
            }
            return std::nullopt;
        };
        const std::optional<ArgRec> x = read(compare.args[0]);
        if (!x) return {};
        const std::optional<ArgRec> y = read(compare.args[1]);
        if (!y) return {};
        ArgRec self;
        self.kind = 1;
        out.push_back(compare);
        out.back().args[0] = *x;
        out.back().args[1] = *y;
        self.ref = static_cast<u32>(out.size() - 1);
        if (pseudo) {
            out.push_back(flags);
            out.back().args[0].ref = self.ref;
            self.ref = static_cast<u32>(out.size() - 1);
        }
        out.push_back(fn.insts[set]);
        out.back().args[0].ref = self.ref;
        return out;
    }

    void Insert(const std::vector<std::vector<InstRec>>& added) {
        std::vector<InstRec> insts;
        insts.reserve(fn.insts.size() + 16);
        std::vector<u32> remap(fn.insts.size(), 0);
        for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
            BlockRec& b = fn.blocks[bi];
            const u32 first = static_cast<u32>(insts.size());
            for (InstRec i : added[bi]) {
                for (int a = 0; a < i.nargs; ++a) {
                    if (i.args[a].kind == 1) i.args[a].ref += first;
                }
                insts.push_back(i);
            }
            for (u32 g = b.first_inst; g < b.first_inst + b.num_insts; ++g) {
                remap[g] = static_cast<u32>(insts.size());
                insts.push_back(fn.insts[g]);
                for (int a = 0; a < insts.back().nargs; ++a) {
                    if (ArgRec& arg = insts.back().args[a]; arg.kind == 1) arg.ref = remap[arg.ref];
                }
            }
            if (b.term_value != ~0u) b.term_value = remap[b.term_value];
            b.first_inst = first;
            b.num_insts = static_cast<u32>(insts.size()) - first;
            if (!added[bi].empty()) b.independent_inputs = false;
        }
        fn.insts = std::move(insts);
    }

    FunctionIR& fn;
};

// Pass 5: Inter-block GuestState Dead Store Elimination (all 32 GPRs + 32 Q vectors) + Intra-block DCE.
void DeadStoreAndCodeElim(FunctionIR& fn, bool aapcs_abi, bool preempt) {
    const size_t nb = fn.blocks.size();
    if (nb == 0) return;

    std::vector<std::vector<size_t>> succs, preds;
    std::vector<bool> reachable;
    BuildCFG(fn, succs, preds, reachable);

    std::vector<u32> gpr_use(nb, 0), gpr_def(nb, 0);
    std::vector<u32> q_use(nb, 0), q_def(nb, 0);
    // Preemption can expose every guest register before a loop iteration.
    std::vector<bool> polled(nb, false);
    if (preempt) {
        std::vector<bool> headers, members, entered;
        NxCpu::Aot::Cfg::MarkLoops(succs, preds, headers, members, nullptr, &entered);
        for (size_t i = 0; i < nb; ++i) {
            polled[i] = headers[i] || entered[i];
        }
    }
    std::vector<bool> blk_barrier(nb, false);

    for (size_t bi = 0; bi < nb; ++bi) {
        const BlockRec& b = fn.blocks[bi];
        u32 gd = 0, qd = 0;
        for (u32 k = 0; k < b.num_insts; ++k) {
            const InstRec& i = fn.insts[b.first_inst + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (MayBarrier(o)) {
                blk_barrier[bi] = true;
                gpr_use[bi] |= ~gd;
                q_use[bi] |= ~qd;
                continue;
            }
            const int gg = GuestGprOf(i);
            if (gg >= 0) {
                if (IsGuestGprWrite(o)) {
                    gd |= 1u << gg;
                    gpr_def[bi] |= 1u << gg;
                } else if (!((gd >> gg) & 1u)) {
                    gpr_use[bi] |= 1u << gg;
                }
            }
            const int qq = GuestQOf(i);
            if (qq >= 0) {
                if (IsGuestQWrite(o)) {
                    qd |= 1u << qq;
                    q_def[bi] |= 1u << qq;
                } else if (!((qd >> qq) & 1u)) {
                    q_use[bi] |= 1u << qq;
                }
            }
        }
    }

    const std::vector<u32> gpr_read = gpr_use, q_read = q_use;  // without the polls
    for (size_t i = 0; i < nb; ++i) {
        if (polled[i]) gpr_use[i] = q_use[i] = ~0u;
    }

    std::vector<u32> gpr_live_in(nb, 0), q_live_in(nb, 0);
    // Registers read at a block's exit beyond its successors. aapcs_abi: assumed AAPCS.
    const auto term_live = [&](size_t bi, u32 at_return, u32 at_call) -> u32 {
        const BlockKind bk = static_cast<BlockKind>(fn.blocks[bi].kind);
        if (bk == BlockKind::Jump || bk == BlockKind::Cond || bk == BlockKind::CheckBit) return 0u;
        if (aapcs_abi && bk == BlockKind::Return) return at_return;
        if (aapcs_abi && (bk == BlockKind::Call || bk == BlockKind::CallIndirect)) return at_call;
        return ~0u;
    };
    const auto live_out_gpr = [&](size_t bi) { return term_live(bi, ~kReturnDeadGprs, ~kCallDeadGprs); };
    const auto live_out_q = [&](size_t bi) { return term_live(bi, ~kReturnDeadQs, ~kCallDeadQs); };

    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = nb; bi-- > 0;) {
            u32 go = live_out_gpr(bi);
            u32 qo = live_out_q(bi);
            for (size_t s : succs[bi]) {
                go |= gpr_live_in[s];
                qo |= q_live_in[s];
            }
            const u32 gi = gpr_use[bi] | (go & ~gpr_def[bi]);
            const u32 qi = q_use[bi] | (qo & ~q_def[bi]);
            if (gi != gpr_live_in[bi] || qi != q_live_in[bi]) {
                gpr_live_in[bi] = gi;
                q_live_in[bi] = qi;
                changed = true;
            }
        }
    }

    // Eliminate dead GuestState writes, then dead pure instructions
    for (size_t bi = 0; bi < nb; ++bi) {
        const BlockRec& b = fn.blocks[bi];
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;
        u32 gl = live_out_gpr(bi);
        u32 ql = live_out_q(bi);
        for (size_t s : succs[bi]) {
            gl |= gpr_live_in[s];
            ql |= q_live_in[s];
        }
        // What each successor reads, and the same if a poll does not count
        std::array<u32, 2> gpr_past{~0u, ~0u}, gpr_past_poll{~0u, ~0u}, q_past{~0u, ~0u}, q_past_poll{~0u, ~0u};
        const BlockKind kind = static_cast<BlockKind>(b.kind);
        for (int s = 0; s < (kind == BlockKind::Jump ? 1 : kind == BlockKind::Cond || kind == BlockKind::CheckBit ? 2 : 0); ++s) {
            const int t = NxCpu::Aot::Cfg::Find(fn.blocks, b.succ[s]);
            if (t < 0) continue;
            gpr_past[s] = gpr_live_in[t];
            q_past[s] = q_live_in[t];
            u32 go = live_out_gpr(t), qo = live_out_q(t);
            for (size_t next : succs[t]) {
                go |= gpr_live_in[next];
                qo |= q_live_in[next];
            }
            gpr_past_poll[s] = gpr_read[t] | (go & ~gpr_def[t]);
            q_past_poll[s] = q_read[t] | (qo & ~q_def[t]);
        }
        const auto mark = [](InstRec& i, u32 bit, const std::array<u32, 2>& past, const std::array<u32, 2>& past_poll) {
            for (int s = 0; s < 2; ++s) {
                if (!(past[s] & bit)) i.flags |= InstUnreadPast << s;
                if (!(past_poll[s] & bit)) i.flags |= InstUnreadPastPoll << s;
            }
        };
        u32 gpr_seen = 0, q_seen = 0;  // read or written later in the block
        for (u32 k = n; k-- > 0;) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (MayBarrier(o)) {
                gl = ~0u;
                ql = ~0u;
                gpr_seen = q_seen = ~0u;
                continue;
            }
            const int gg = GuestGprOf(i);
            if (gg >= 0) {
                if (IsGuestGprWrite(o)) {
                    if (!((gl >> gg) & 1u)) {
                        i.opcode = O(Op::Void);
                        i.nargs = 0;
                    } else {
                        gl &= ~(1u << gg);
                        if (!((gpr_seen >> gg) & 1u)) mark(i, 1u << gg, gpr_past, gpr_past_poll);
                    }
                } else {
                    gl |= 1u << gg;
                }
                gpr_seen |= 1u << gg;
            }
            const int qq = GuestQOf(i);
            if (qq >= 0) {
                if (IsGuestQWrite(o)) {
                    if (!((ql >> qq) & 1u)) {
                        i.opcode = O(Op::Void);
                        i.nargs = 0;
                    } else {
                        ql &= ~(1u << qq);
                        if (!((q_seen >> qq) & 1u)) mark(i, 1u << qq, q_past, q_past_poll);
                    }
                } else {
                    ql |= 1u << qq;
                }
                q_seen |= 1u << qq;
            }
        }

        // Intra-block DCE (reverse liveness of SSA values)
        std::vector<bool> live_val(n, false);
        if (b.term_value != ~0u && b.term_value >= base && b.term_value < base + n) {
            live_val[b.term_value - base] = true;
        }
        for (u32 k = n; k-- > 0;) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (!live_val[k] && !HasSideEffect(o)) {
                i.opcode = O(Op::Void);
                i.nargs = 0;
                continue;
            }
            for (int a = 0; a < i.nargs; ++a) {
                if (i.args[a].kind == 1 && i.args[a].ref >= base && i.args[a].ref < base + n) {
                    live_val[i.args[a].ref - base] = true;
                }
            }
        }
    }
}

// Pass 6: Re-plan write-tracking groups across merged/forwarded blocks + recompute exact InstRec::uses.
void ReplanWriteTrackingAndUses(FunctionIR& fn) {
    for (InstRec& i : fn.insts) {
        i.uses = 0;
        i.flags &= ~(InstWriteTrackSkip | InstWriteTrackGroup);
        i.wt_first = 0;
        i.wt_last = 0;
    }

    for (const BlockRec& b : fn.blocks) {
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;

        // Recompute exact uses
        for (u32 k = 0; k < n; ++k) {
            const InstRec& i = fn.insts[base + k];
            if (i.opcode == O(Op::Void) || i.opcode == O(Op::Identity)) continue;
            for (int a = 0; a < i.nargs; ++a) {
                if (i.args[a].kind == 1 && i.args[a].ref < fn.insts.size()) {
                    ++fn.insts[i.args[a].ref].uses;
                }
            }
        }

        // SplitAddress on serialized InstRec
        const auto split_addr = [&](const ArgRec& arg) -> std::pair<u32, s64> {
            if (arg.kind != 1 || arg.ref < base || arg.ref >= base + n) return {~0u, 0};
            const InstRec& ai = fn.insts[arg.ref];
            const u16 ao = ai.opcode;
            if ((ao == O(Op::Add64) || ao == O(Op::Sub64)) && ai.args[0].kind == 1 && ai.args[1].kind == 2 &&
                ai.args[2].kind == 2) {
                const bool neutral = (ao == O(Op::Add64)) ? (ai.args[2].imm == 0) : (ai.args[2].imm == 1);
                if (neutral) {
                    const s64 imm = static_cast<s64>(ai.args[1].imm);
                    if (!(ao == O(Op::Sub64) && imm == INT64_MIN)) {
                        return {ai.args[0].ref, ao == O(Op::Add64) ? imm : -imm};
                    }
                }
            }
            return {arg.ref, 0};
        };

        constexpr u64 max_span = 4096;
        struct WtGroup {
            u32 base_ref = ~0u;
            s64 first = 0, last = 0;
            std::vector<std::pair<u32, s64>> stores;
        };
        std::vector<WtGroup> groups;
        const auto flush_group = [&](WtGroup& g) {
            if (g.stores.size() >= 2) {
                const s64 offset = g.stores.back().second;
                for (size_t idx = 0; idx + 1 < g.stores.size(); ++idx) {
                    fn.insts[g.stores[idx].first].flags |= InstWriteTrackSkip;
                }
                InstRec& tail = fn.insts[g.stores.back().first];
                tail.flags |= InstWriteTrackGroup;
                tail.wt_first = static_cast<s32>(g.first - offset);
                tail.wt_last = static_cast<s32>(g.last - offset);
            }
            g.stores.clear();
        };
        const auto close_all = [&] {
            for (WtGroup& g : groups) flush_group(g);
            groups.clear();
        };

        for (u32 k = 0; k < n; ++k) {
            const InstRec& i = fn.insts[base + k];
            if (const s64 bytes = PlainWriteBytes(i.opcode); bytes != 0) {
                const auto [wb, off] = split_addr(i.args[1]);
                if (wb == ~0u) continue;
                if (off > INT64_MAX - (bytes - 1)) continue;
                const s64 wlast = off + (bytes - 1);
                WtGroup* target = nullptr;
                for (WtGroup& g : groups) {
                    if (g.base_ref == wb) {
                        target = &g;
                        break;
                    }
                }
                if (!target) {
                    groups.push_back(WtGroup{wb, off, wlast, {}});
                    target = &groups.back();
                } else if (static_cast<u64>(std::max(target->last, wlast)) -
                           static_cast<u64>(std::min(target->first, off)) >= max_span) {
                    flush_group(*target);
                    target->first = off;
                    target->last = wlast;
                } else {
                    target->first = std::min(target->first, off);
                    target->last = std::max(target->last, wlast);
                }
                target->stores.emplace_back(base + k, off);
            } else if (MayBarrier(i.opcode)) {
                close_all();
            }
        }
        close_all();
    }
}

// FCCMP compares zeros when its condition fails, to raise no exception. Other constants do as well: those whose
// comparison tells its readers what the flags of the failed condition would (see aot_flag_chain.h).
void ChooseFailedOperands(FunctionIR& fn) {
    std::vector<u32> uses(fn.insts.size());
    for (const InstRec& i : fn.insts) {
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1) ++uses[i.args[a].ref];
        }
    }
    for (const BlockRec& b : fn.blocks) {
        const u32 end = b.first_inst + b.num_insts;
        for (u32 set = b.first_inst; set < end; ++set) {
            if (fn.insts[set].opcode != O(Op::A64SetNZCV)) continue;
            const std::optional<FlagChain> chain = ReadFlagChain(fn, b.first_inst, set);
            if (!chain) continue;
            InstRec& compare = fn.insts[chain->compare];
            const bool wide = compare.opcode == O(Op::FPCompare64);
            if (!wide && compare.opcode != O(Op::FPCompare32)) continue;
            std::array<ArgRec*, 2> failed{};
            for (int a = 0; a < 2; ++a) {
                if (compare.args[a].kind != 1 || uses[compare.args[a].ref] != 1) continue;
                InstRec& v = fn.insts[compare.args[a].ref];
                const bool select = v.opcode == O(Op::ConditionalSelect32) || v.opcode == O(Op::ConditionalSelect64);
                if (select && v.args[0].imm == chain->cond && v.args[2].kind == 2 && v.args[2].imm == 0) failed[a] = &v.args[2];
            }
            if (!failed[0] || !failed[1]) continue;
            std::array<int, 14> readers{};
            u32 g = set + 1;
            for (; g < end && fn.insts[g].opcode != O(Op::A64SetNZCV) && fn.insts[g].opcode != O(Op::A64SetNZCVRaw); ++g) {
                const InstRec& i = fn.insts[g];
                const bool select = i.opcode == O(Op::ConditionalSelect32) || i.opcode == O(Op::ConditionalSelect64) ||
                                    i.opcode == O(Op::ConditionalSelectNZCV);
                if (select && i.args[0].imm < 14) ++readers[i.args[0].imm];
            }
            if (g == end && b.kind == static_cast<u32>(BlockKind::Cond) && b.cond < 14) ++readers[b.cond];
            const u64 one = wide ? 0x3FF0000000000000u : 0x3F800000u;
            const std::array<std::pair<u64, u64>, 3> pairs{{{0, 0}, {0, one}, {one, 0}}};
            const auto served = [&](const std::pair<u64, u64>& pair) {
                failed[0]->imm = pair.first;
                failed[1]->imm = pair.second;
                const std::optional<FlagChain> with = ReadFlagChain(fn, b.first_inst, set);
                int count = 0;
                for (u32 cond = 0; cond < readers.size(); ++cond) count += with->SameResult(cond) ? readers[cond] : 0;
                return count;
            };
            served(*std::ranges::max_element(pairs, {}, served));  // leaves the best pair
        }
    }
}

}  // namespace

// Pass 2b: Intra-block stack [sp + off] store-to-load forwarding (plain non-ordered accesses only).
// Eliminates redundant stack reloads (e.g. stp/ldp x29,x30 after multi-level PGO inlining) and exposes
// constant X30 values so `X30 == resume` CheckBit guards fold away cleanly. Any non-SP store, barrier,
// ordered access, or exclusive op invalidates all tracked stack slots (100% sound against aliasing).
bool ForwardStackSlots(FunctionIR& fn) {
    struct StackSlot {
        u32 root = 0;
        s64 off = 0;
        u8 bytes = 0;
        u8 kind = 0;  // 1 = ref, 2 = imm
        u32 ref = 0;
        u64 imm = 0;
        u16 val_type = 0;
    };
    // LDAR, STLR, LDAPR and the rarer kinds after them
    constexpr u64 kOrdered = static_cast<u64>(Dynarmic::IR::AccType::ORDERED);
    bool any_change = false;
    for (const BlockRec& b : fn.blocks) {
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;
        if (n < 3) continue;
        std::vector<u32> sp_root(n, 0);
        std::vector<s64> sp_off(n, 0);
        std::vector<u32> fwd_ref(n, ~0u);
        std::vector<bool> has_imm(n, false);
        std::vector<u64> imm_val(n, 0);
        std::vector<u32> imm_reads;
        std::vector<StackSlot> slots;
        u32 next_root = 0;

        const auto resolve_arg = [&](ArgRec& arg, const InstRec& inst, int a) {
            if (arg.kind != 1 || arg.ref < base || arg.ref >= base + n) return;
            u32 r = arg.ref;
            while (r >= base && r < base + n && fwd_ref[r - base] != ~0u) {
                r = fwd_ref[r - base];
            }
            arg.ref = r;
            if (r >= base && r < base + n && has_imm[r - base] && CanUseImm(inst, a)) {
                arg.kind = 2;
                arg.imm = imm_val[r - base];
                arg.ref = 0;
            }
        };

        const auto get_sp_addr = [&](const ArgRec& a, u32& root, s64& off) -> bool {
            if (a.kind != 1 || a.ref < base || a.ref >= base + n) return false;
            const u32 rk = a.ref - base;
            if (sp_root[rk] == 0) return false;
            root = sp_root[rk];
            off = sp_off[rk];
            return true;
        };

        for (u32 k = 0; k < n; ++k) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (!IsPseudo(o)) {
                for (int a = 0; a < i.nargs; ++a) resolve_arg(i.args[a], i, a);
                u64 folded = 0;
                if (!HasSideEffect(o) && EvalConstOp(i, has_imm, imm_val, base, folded)) {
                    has_imm[k] = true;
                    imm_val[k] = folded;
                }
            }
            if (o == O(Op::A64GetSP)) {
                sp_root[k] = ++next_root;
                sp_off[k] = 0;
                continue;
            }
            if ((o == O(Op::Add64) || o == O(Op::Sub64)) && i.args[1].kind == 2 && i.args[2].kind == 2) {
                const bool is_sub = (o == O(Op::Sub64));
                const bool neutral = is_sub ? (i.args[2].imm == 1) : (i.args[2].imm == 0);
                u32 r = 0;
                s64 boff = 0;
                if (neutral && get_sp_addr(i.args[0], r, boff)) {
                    const s64 imm = static_cast<s64>(i.args[1].imm);
                    if (!(is_sub && imm == INT64_MIN) && imm >= -(s64{1} << 20) && imm <= (s64{1} << 20)) {
                        const s64 delta = is_sub ? -imm : imm;
                        if (boff >= -(s64{1} << 24) && boff <= (s64{1} << 24)) {
                            sp_root[k] = r;
                            sp_off[k] = boff + delta;
                        }
                    }
                }
                continue;
            }
            if (MayBarrier(o) ||
                o == O(Op::A64ExclusiveReadMemory8) || o == O(Op::A64ExclusiveReadMemory16) ||
                o == O(Op::A64ExclusiveReadMemory32) || o == O(Op::A64ExclusiveReadMemory64) ||
                o == O(Op::A64ExclusiveReadMemory128) || o == O(Op::A64ExclusiveWriteMemory8) ||
                o == O(Op::A64ExclusiveWriteMemory16) || o == O(Op::A64ExclusiveWriteMemory32) ||
                o == O(Op::A64ExclusiveWriteMemory64) || o == O(Op::A64ExclusiveWriteMemory128)) {
                slots.clear();
                continue;
            }
            if (const s64 wb = PlainWriteBytes(o); wb != 0) {
                const bool ordered = i.args[3].kind != 2 || i.args[3].imm >= kOrdered;
                u32 r = 0;
                s64 off = 0;
                if (ordered || !get_sp_addr(i.args[1], r, off)) {
                    slots.clear();
                    continue;
                }
                std::erase_if(slots, [&](const StackSlot& s) {
                    return s.root != r || (s.off < off + wb && off < s.off + s.bytes);
                });
                if ((wb == 4 || wb == 8 || wb == 16) && slots.size() < 32) {
                    const u16 need_t = wb == 16 ? kU128 : (wb == 8 ? kU64 : kU32);
                    if (i.args[2].kind == 1 && i.args[2].ref >= base && i.args[2].ref < base + k &&
                        (fn.insts[i.args[2].ref].type & need_t) != 0) {
                        slots.push_back({r, off, static_cast<u8>(wb), 1, i.args[2].ref, 0, need_t});
                    } else if (i.args[2].kind == 2 && (wb == 4 || wb == 8)) {
                        const u64 val = wb == 4 ? (i.args[2].imm & 0xFFFFFFFFull) : i.args[2].imm;
                        slots.push_back({r, off, static_cast<u8>(wb), 2, 0, val, need_t});
                    }
                }
                continue;
            }
            const bool narrow_read = o == O(Op::A64ReadMemory8) || o == O(Op::A64ReadMemory16);
            if (narrow_read || o == O(Op::A64ReadMemory32) || o == O(Op::A64ReadMemory64) || o == O(Op::A64ReadMemory128)) {
                if (i.args[2].kind != 2 || i.args[2].imm >= kOrdered) {
                    // Load-acquire: another thread may have written to this stack before its release
                    slots.clear();
                    continue;
                }
                if (narrow_read) continue;
                const u8 rb = o == O(Op::A64ReadMemory128) ? 16 : (o == O(Op::A64ReadMemory64) ? 8 : 4);
                const u16 need_t = rb == 16 ? kU128 : (rb == 8 ? kU64 : kU32);
                u32 r = 0;
                s64 off = 0;
                if (!get_sp_addr(i.args[1], r, off) || (i.type & need_t) == 0) continue;
                for (const StackSlot& s : slots) {
                    if (s.root == r && s.off == off && s.bytes == rb && s.val_type == need_t) {
                        if (s.kind == 1) {
                            fwd_ref[k] = s.ref;
                            i.opcode = O(Op::Void);
                            i.nargs = 0;
                            any_change = true;
                        } else if (s.kind == 2) {
                            has_imm[k] = true;
                            imm_val[k] = s.imm;
                            imm_reads.push_back(k);
                            any_change = true;
                        }
                        break;
                    }
                }
            }
        }
        // Drop immediate-forwarded stack reads that have zero remaining SSA users in this block.
        if (!imm_reads.empty()) {
            std::vector<u8> used(n, 0);
            if (b.term_value != ~0u && b.term_value >= base && b.term_value < base + n) {
                used[b.term_value - base] = 1;
            }
            for (u32 k = 0; k < n; ++k) {
                const InstRec& inst = fn.insts[base + k];
                if (inst.opcode == O(Op::Void) || inst.opcode == O(Op::Identity)) continue;
                for (int a = 0; a < inst.nargs; ++a) {
                    if (inst.args[a].kind == 1 && inst.args[a].ref >= base && inst.args[a].ref < base + n) {
                        used[inst.args[a].ref - base] = 1;
                    }
                }
            }
            for (u32 k : imm_reads) {
                if (!used[k]) {
                    fn.insts[base + k].opcode = O(Op::Void);
                    fn.insts[base + k].nargs = 0;
                }
            }
        }
    }
    return any_change;
}

FunctionIR OptimizeFunctionIR(FunctionIR fn, bool aapcs_abi, bool preempt) {
    if (fn.blocks.empty() || !fn.error.empty()) {
        return fn;
    }
    MergeSinglePredBlocks(fn);
    ForwardBlockGuestState(fn);
    const bool stack_fwd = ForwardStackSlots(fn);
    if (stack_fwd) ForwardBlockGuestState(fn);
    InterBlockConstProp(fn);
    // If constant propagation (e.g. folded X30 == resume guard) collapsed a branch into Jump,
    // prune the unreachable cold block and merge the resulting single-predecessor chain.
    const size_t before_blocks = fn.blocks.size();
    MergeSinglePredBlocks(fn);
    if (fn.blocks.size() < before_blocks) {
        ForwardBlockGuestState(fn);
        if (ForwardStackSlots(fn)) ForwardBlockGuestState(fn);
        InterBlockConstProp(fn);
    }
    SimplifyAlgebraic(fn);
    fn.publish_exclusives = ReadsWhileReserved(fn);
    PairExclusives(fn);
    CompareCopies(fn).Run();
    ChooseFailedOperands(fn);
    DeadStoreAndCodeElim(fn, aapcs_abi, preempt);
    ReplanWriteTrackingAndUses(fn);
    return fn;
}

}  // namespace NxCpu::Aot::Internal
