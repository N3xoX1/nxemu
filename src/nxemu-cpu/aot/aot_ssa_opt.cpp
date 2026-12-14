// C2.0 spike: function-wide CFG + SSA optimization pipeline for the own x64 backend.
#include "aot_ir_types.h"

#include "aot_cfg.h"
#include <algorithm>
#include <array>
#include <map>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "dynarmic/ir/opcodes.h"

namespace NxCpu::Aot::Internal {
namespace {

using Op = Dynarmic::IR::Opcode;
constexpr u16 O(Op o) { return static_cast<u16>(o); }

constexpr u16 kU32 = 1 << 8, kU64 = 1 << 9;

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
            fn.blocks[a].import_call = fn.blocks[b].import_call;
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

    std::vector<bool> evaluated(nb, false);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            State st_in;
            if (bi == 0) {
                st_in = entry_in;
            } else {
                for (size_t p : preds[bi]) {
                    if (!reachable[p]) continue;
                    for (int g = 0; g < 32; ++g) {
                        meet_reg(st_in.tag[g], st_in.val[g], out_st[p].tag[g], out_st[p].val[g]);
                    }
                }
            }
            if (evaluated[bi] && !(st_in != in_st[bi])) continue;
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
    }
}

// Pass 4: Intra-block algebraic simplification (bitwise mask/or chains, identity ops, associative add/sub).
void SimplifyAlgebraic(FunctionIR& fn) {
    std::vector<bool> has_pseudo(fn.insts.size(), false);
    for (const InstRec& i : fn.insts) {
        if (IsPseudo(i.opcode) && i.args[0].kind == 1 && i.args[0].ref < has_pseudo.size()) {
            has_pseudo[i.args[0].ref] = true;
        }
    }

    for (const BlockRec& b : fn.blocks) {
        const u32 base = b.first_inst;
        const u32 n = b.num_insts;
        std::vector<u32> fwd_ref(n, ~0u);
        std::map<std::pair<u64, u32>, u32> lanes;  // (opcode << 8 | lane, vector) -> first VectorGetElement

        const auto resolve = [&](ArgRec& arg) {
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
                    resolve(i.args[a]);
                }
            }
            if (has_pseudo[base + k]) continue;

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
            // ZeroExtendLongToQuad into SetD/SetS, and back out with VectorGetElement), and the same
            // lane of the same vector read twice in a block is one value.
            if ((o == O(Op::VectorGetElement64) || o == O(Op::VectorGetElement32)) && i.args[0].kind == 1 &&
                i.args[1].kind == 2 && i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& q = fn.insts[i.args[0].ref];
                const auto in_block = [&](const ArgRec& a) { return a.kind == 1 && a.ref >= base && a.ref < base + k; };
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
                const std::pair<u64, u32> key = std::make_pair((u64{o} << 8) | (i.args[1].imm & 0xFF), i.args[0].ref);
                if (const std::map<std::pair<u64, u32>, u32>::iterator it = lanes.find(key); it != lanes.end()) {
                    fwd_ref[k] = it->second;
                    continue;
                }
                lanes.emplace(key, base + k);
            }

            const bool is_w = (i.type & kU64) != 0;
            const u64 full_mask = is_w ? ~u64{0} : 0xFFFFFFFFull;

            // Identity ops: x + 0, x - 0, x | 0, x ^ 0, x & ~0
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

            // Bitwise chains: (x & M1) & M2 -> x & (M1 & M2); ((x | C1) & M2) when (C1 & M2)==0 -> x & M2
            if ((o == O(Op::And32) || o == O(Op::And64)) && i.args[0].kind == 1 && i.args[1].kind == 2 &&
                i.args[0].ref >= base && i.args[0].ref < base + k) {
                const InstRec& prev = fn.insts[i.args[0].ref];
                const u64 m2 = i.args[1].imm & full_mask;
                if (prev.opcode == o && prev.args[0].kind == 1 && prev.args[1].kind == 2) {
                    const u64 m1 = prev.args[1].imm & full_mask;
                    if ((m1 & m2) == m1) {
                        fwd_ref[k] = i.args[0].ref;  // already masked by m1 <= m2
                    } else {
                        i.args[0] = prev.args[0];
                        i.args[1].imm = m1 & m2;
                    }
                    continue;
                }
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
                        } else {
                            i.args[0] = prev.args[0];
                        }
                        continue;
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
                    } else {
                        i.args[0] = prev.args[0];
                        i.args[1].imm = c1 | c2;
                    }
                    continue;
                }
            }
        }
    }
}

// Pass 5: Inter-block GuestState Dead Store Elimination (all 32 GPRs + 32 Q vectors) + Intra-block DCE.
using AbiRegs = NxCpu::Aot::AbiScan::Regs;

void DeadStoreAndCodeElim(FunctionIR& fn, bool aapcs_abi, bool preempt) {
    const size_t nb = fn.blocks.size();
    if (nb == 0) return;

    std::vector<std::vector<size_t>> succs, preds;
    std::vector<bool> reachable;
    BuildCFG(fn, succs, preds, reachable);

    std::vector<u32> gpr_use(nb, 0), gpr_def(nb, 0);
    std::vector<u32> q_use(nb, 0), q_def(nb, 0);
    // Preemption can expose every guest register before a loop iteration.
    if (preempt) {
        std::vector<bool> headers, members;
        NxCpu::Aot::Cfg::MarkLoops(succs, preds, headers, members);
        for (size_t i = 0; i < nb; ++i) {
            if (headers[i]) gpr_use[i] = q_use[i] = ~0u;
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

    std::vector<u32> gpr_live_in(nb, 0), q_live_in(nb, 0);
    // Registers read at a block's exit beyond its successors. aapcs_abi: assumed AAPCS. Verified
    // ABI facts (fn.abi_known): the AAPCS sets plus what AbiScan found readers for.
    const bool verified = !aapcs_abi && fn.abi_known;
    const auto call_keep = [&](size_t bi) -> AbiRegs {
        const std::map<u64, NxCpu::Aot::AbiScan::Regs>::iterator it = fn.call_keep.find(fn.blocks[bi].end_pc);
        return it == fn.call_keep.end() ? AbiRegs::All() : it->second;
    };
    const auto term_live_gpr = [&](size_t bi) -> u32 {
        const BlockKind bk = static_cast<BlockKind>(fn.blocks[bi].kind);
        if (bk == BlockKind::Jump || bk == BlockKind::Cond || bk == BlockKind::CheckBit) return 0u;
        if (aapcs_abi || verified) {
            if (bk == BlockKind::Return) return 0xFFF8010Fu | (verified ? fn.ret_keep.x : 0u);  // X0..X3, X8, X19..X31
            // No verified callee facts exist for an indirect target.
            if (bk == BlockKind::CallIndirect) return verified ? ~0u : 0xFFFC01FFu;
            if (bk == BlockKind::Call) return 0xFFFC01FFu | (verified ? call_keep(bi).x : 0u);
        }
        return ~0u;
    };
    const auto term_live_q = [&](size_t bi) -> u32 {
        const BlockKind bk = static_cast<BlockKind>(fn.blocks[bi].kind);
        if (bk == BlockKind::Jump || bk == BlockKind::Cond || bk == BlockKind::CheckBit) return 0u;
        if (aapcs_abi || verified) {
            if (bk == BlockKind::Return) return 0x0000FF0Fu | (verified ? fn.ret_keep.q : 0u);  // Q0..Q3, Q8..Q15
            if (bk == BlockKind::CallIndirect) return verified ? ~0u : 0x0000FFFFu;
            if (bk == BlockKind::Call) return 0x0000FFFFu | (verified ? call_keep(bi).q : 0u);
        }
        return ~0u;
    };

    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = nb; bi-- > 0;) {
            u32 go = term_live_gpr(bi);
            u32 qo = term_live_q(bi);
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
        u32 gl = term_live_gpr(bi);
        u32 ql = term_live_q(bi);
        for (size_t s : succs[bi]) {
            gl |= gpr_live_in[s];
            ql |= q_live_in[s];
        }
        for (u32 k = n; k-- > 0;) {
            InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (MayBarrier(o)) {
                gl = ~0u;
                ql = ~0u;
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
                    }
                } else {
                    gl |= 1u << gg;
                }
            }
            const int qq = GuestQOf(i);
            if (qq >= 0) {
                if (IsGuestQWrite(o)) {
                    if (!((ql >> qq) & 1u)) {
                        i.opcode = O(Op::Void);
                        i.nargs = 0;
                    } else {
                        ql &= ~(1u << qq);
                    }
                } else {
                    ql |= 1u << qq;
                }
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

        constexpr s64 max_span = 4096;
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
                const s64 wlast = off + bytes - 1;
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
                } else if (std::max(target->last, wlast) - std::min(target->first, off) >= max_span) {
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

}  // namespace

FunctionIR OptimizeFunctionIR(FunctionIR fn, bool aapcs_abi, bool preempt) {
    if (fn.blocks.empty() || !fn.error.empty()) {
        return fn;
    }
    MergeSinglePredBlocks(fn);
    ForwardBlockGuestState(fn);
    InterBlockConstProp(fn);
    SimplifyAlgebraic(fn);
    DeadStoreAndCodeElim(fn, aapcs_abi, preempt);
    ReplanWriteTrackingAndUses(fn);
    return fn;
}

}  // namespace NxCpu::Aot::Internal
