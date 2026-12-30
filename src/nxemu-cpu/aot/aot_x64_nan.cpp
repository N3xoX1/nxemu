// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// NaN checks at the end of a chain of operations. x86 and ARM agree on a result unless it is a NaN,
// and a NaN operand makes the result of an arithmetic operation a NaN. So an operation whose result
// is only read by checked arithmetic of its block, also through operations that move lanes, needs no
// check of its own. When the check fails, cold code does the chain again and gives each NaN its ARM value.
//
// With opts.FloatTraps() the processor reports invalid operations, and only fused operations need a check:
// they alone have quiet NaN operands that x86 and ARM do not choose from in the same order.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

namespace NxCpu::Aot::Internal::X64 {

namespace {

enum class NanOp : u8 {
    None,
    Add, Sub, Mul, Div, Sqrt,
    MulAdd, MulSub,  // chainable FMA when fma_fz0_used (FPCR == 0 guaranteed by entry guard)
    Neg, Abs,  // keep a NaN operand a NaN, make none
    Lanes,     // moves whole elements: a NaN that does not reach the check is not read
    Last,      // only the end of a chain: checked for more than NaNs, or shuffles its operands
};

struct NanInfo {
    NanOp op = NanOp::None;
    bool wide = false;
    bool vec = false;
    s8 second = -1;  // argument with the second operand
    s8 third = -1;   // argument with the third operand (FMA)
};

NanInfo Classify(u16 opcode, bool fma_chain) {
    switch (static_cast<Op>(opcode)) {
    case Op::FPAdd32: return {NanOp::Add, false, false};
    case Op::FPAdd64: return {NanOp::Add, true, false};
    case Op::FPSub32: return {NanOp::Sub, false, false};
    case Op::FPSub64: return {NanOp::Sub, true, false};
    case Op::FPMul32: return {NanOp::Mul, false, false};
    case Op::FPMul64: return {NanOp::Mul, true, false};
    case Op::FPDiv32: return {NanOp::Div, false, false};
    case Op::FPDiv64: return {NanOp::Div, true, false};
    case Op::FPSqrt32: return {NanOp::Sqrt, false, false};
    case Op::FPSqrt64: return {NanOp::Sqrt, true, false};
    case Op::FPNeg32: return {NanOp::Neg, false, false};
    case Op::FPNeg64: return {NanOp::Neg, true, false};
    case Op::FPAbs32: return {NanOp::Abs, false, false};
    case Op::FPAbs64: return {NanOp::Abs, true, false};
    case Op::FPMulAdd32: return {fma_chain ? NanOp::MulAdd : NanOp::Last, false, false};
    case Op::FPMulSub32: return {fma_chain ? NanOp::MulSub : NanOp::Last, false, false};
    case Op::FPMulAdd64: return {fma_chain ? NanOp::MulAdd : NanOp::Last, true, false};
    case Op::FPMulSub64: return {fma_chain ? NanOp::MulSub : NanOp::Last, true, false};
    case Op::FPVectorAdd32: return {NanOp::Add, false, true};
    case Op::FPVectorAdd64: return {NanOp::Add, true, true};
    case Op::FPVectorSub32: return {NanOp::Sub, false, true};
    case Op::FPVectorSub64: return {NanOp::Sub, true, true};
    case Op::FPVectorMul32: return {NanOp::Mul, false, true};
    case Op::FPVectorMul64: return {NanOp::Mul, true, true};
    case Op::FPVectorDiv32: return {NanOp::Div, false, true};
    case Op::FPVectorDiv64: return {NanOp::Div, true, true};
    case Op::FPVectorSqrt32: return {NanOp::Sqrt, false, true};
    case Op::FPVectorSqrt64: return {NanOp::Sqrt, true, true};
    case Op::FPVectorNeg32: return {NanOp::Neg, false, true};
    case Op::FPVectorNeg64: return {NanOp::Neg, true, true};
    case Op::FPVectorAbs32: return {NanOp::Abs, false, true};
    case Op::FPVectorAbs64: return {NanOp::Abs, true, true};
    case Op::FPVectorMulAdd32: return {fma_chain ? NanOp::MulAdd : NanOp::Last, false, true};
    case Op::FPVectorPairedAdd32: case Op::FPVectorPairedAddLower32: return {NanOp::Last, false, true};
    case Op::FPVectorMulAdd64: return {fma_chain ? NanOp::MulAdd : NanOp::Last, true, true};
    case Op::FPVectorPairedAdd64: return {NanOp::Last, true, true};
    case Op::VectorGetElement32: case Op::VectorBroadcastElement32: case Op::VectorBroadcastElementLower32:
    case Op::VectorBroadcast32: case Op::VectorBroadcastLower32: case Op::VectorReverseElementsInLongGroups32:
        return {NanOp::Lanes, false, true};
    case Op::VectorGetElement64: case Op::VectorBroadcastElement64: case Op::VectorBroadcast64: case Op::VectorZeroUpper:
    case Op::ZeroExtendLongToQuad:
        return {NanOp::Lanes, true, true};
    case Op::VectorInterleaveLower32: case Op::VectorInterleaveUpper32: case Op::VectorDeinterleaveEven32:
    case Op::VectorDeinterleaveOdd32: case Op::VectorTranspose32:
        return {NanOp::Lanes, false, true, 1};
    case Op::VectorInterleaveLower64: case Op::VectorInterleaveUpper64: case Op::VectorTranspose64:
        return {NanOp::Lanes, true, true, 1};
    case Op::VectorSetElement32: return {NanOp::Lanes, false, true, 2};
    case Op::VectorSetElement64: return {NanOp::Lanes, true, true, 2};
    default: return {};
    }
}

// The same for an instruction: a move by bytes keeps the elements that its amount is a multiple of
NanInfo Classify(const InstRec& i, bool fma_chain) {
    const Op o = static_cast<Op>(i.opcode);
    if (o == Op::VectorExtract || o == Op::VectorExtractLower || o == Op::VectorRotateWholeVectorRight) {
        const bool rotate = o == Op::VectorRotateWholeVectorRight;
        const u64 bits = i.args[rotate ? 1 : 2].imm;
        if (bits % 32 == 0) return {NanOp::Lanes, bits % 64 == 0, true, static_cast<s8>(rotate ? -1 : 1), -1};
        return {};
    }
    NanInfo info = Classify(i.opcode, fma_chain);
    if ((info.op >= NanOp::Add && info.op <= NanOp::Div) || info.op == NanOp::MulAdd ||
        info.op == NanOp::MulSub || info.op == NanOp::Last) info.second = 1;
    if (info.op == NanOp::MulAdd || info.op == NanOp::MulSub) info.third = 2;
    return info;
}

constexpr bool IsArithmetic(NanOp op) {
    return op >= NanOp::Add && op <= NanOp::MulSub;
}

constexpr size_t kMaxChain = 16;  // operations done again behind one check
constexpr int kReplayRegs = 5;    // xmm0 to xmm4
constexpr int kReplayBuf = 16 * kReplayRegs;

}  // namespace

// Chooses where to check for NaNs. An unchecked result may go into more arithmetic, into lane moves and
// into the guest registers (the cold code writes these again), and is checked before anything else reads it.
// Runs once `last`, `users` and `xmm_class` of the block are known, before anything relies on the lifetimes:
// the operands of a chain live until its check, for the cold code.
void OwnCompiler::PlanNanChecks(std::vector<std::vector<u32>>& users) {
    const int n = static_cast<int>(users.size());
    nan_covered.assign(n, false);
    if (opts.fast_nan) return;
    const bool traps = opts.FloatTraps();
    std::vector<NanInfo> infos(n);
    const auto fused_at = [&](int k) { return infos[k].op == NanOp::MulAdd || infos[k].op == NanOp::MulSub; };
    // Can its result be a NaN that ARM does not give, with exact operands?
    const auto makes_nan = [&](int k) { return traps ? fused_at(k) : IsArithmetic(infos[k].op); };
    int results = 0;
    for (int k = 0; k < n; ++k) {
        infos[k] = Classify(fn.insts[base + k], fma_fz0_used);
        results += makes_nan(k);
        if (!traps) continue;
        const Op o = static_cast<Op>(fn.insts[base + k].opcode);
        if (o == Op::FPVectorPairedAdd32 || o == Op::FPVectorPairedAddLower32 || o == Op::FPVectorPairedAdd64) infos[k].op = NanOp::None;
        nan_covered[k] = (IsArithmetic(infos[k].op) && !fused_at(k)) || o == Op::FPVectorPairedAdd32 ||
                         o == Op::FPVectorPairedAddLower32 || o == Op::FPVectorPairedAdd64;
    }
    if (results < (traps ? 1 : 2)) return;

    const auto in_xmm = [&](int k) { return xmm_class[k] || (fn.insts[base + k].type & kU128); };
    const auto operand = [&](int k, int which) {  // position of a value operand, -1 if there is none
        const InstRec& i = fn.insts[base + k];
        const int a = which == 0 ? 0 : which == 1 ? infos[k].second : infos[k].third;
        if (a < 0 || i.args[a].kind != 1 || i.args[a].ref < base) return -1;
        return static_cast<int>(i.args[a].ref - base);
    };
    const auto reads_quad = [&](const InstRec& i) {
        const Op o = static_cast<Op>(i.opcode);
        return o == Op::A64GetQ || o == Op::A64GetD || o == Op::A64GetS;
    };

    // open[k]: the result can hold an unchecked NaN. wide[k]: the size of its elements.
    std::vector<bool> open(n, false), wide(n, false);
    const auto passes = [&](int from, int to) {  // a NaN in an element of `from` that `to` reads is in the result
        return (infos[to].op != NanOp::None) && (infos[to].op == NanOp::Lanes ? infos[to].wide || !wide[from] : infos[to].wide == wide[from]);
    };
    for (int k = 0; k < n; ++k) {
        if (makes_nan(k)) {
            open[k] = in_xmm(k) && !users[k].empty() && (last[k] < n || kept_for_edge[k]);
            wide[k] = infos[k].wide;
        } else if (infos[k].op != NanOp::None && infos[k].op != NanOp::Last && in_xmm(k) &&
                   !users[k].empty() && (last[k] < n || kept_for_edge[k])) {
            int sources = 0;
            bool same = true;
            for (int which = 0; which < 2; ++which) {
                const int v = operand(k, which);
                if (v < 0 || !open[v]) continue;
                same &= sources == 0 || wide[k] == wide[v];
                if (sources++ == 0) wide[k] = wide[v];
                same &= passes(v, k);
            }
            open[k] = sources != 0 && same;
        }
    }

    const int never = n + 1;
    std::vector<int> exact_at(n);  // the position after which the result is exact
    for (int k = 0; k < n; ++k) exact_at[k] = open[k] ? never : -1;
    const auto pending = [&](int k, int p) { return exact_at[k] >= p; };  // for a check at p

    // What only moves or negates exact values is exact
    const auto spread = [&] {
        for (int k = 0; k < n; ++k) {
            if (!open[k] || makes_nan(k)) continue;
            bool exact = true;
            for (int which = 0; which < 2; ++which) {
                const int v = operand(k, which);
                exact &= v < 0 || exact_at[v] < k;
            }
            if (!exact) continue;
            open[k] = false;
            exact_at[k] = k - 1;  // so are its readers, in turn
        }
    };

    // First position that needs the exact value, never for a value that only goes through others
    std::vector<int> due(n, never);
    for (int k = 0; k < n; ++k) {
        if (!open[k]) continue;
        for (const u32 u : users[k]) {
            const int at = static_cast<int>(u - base);
            const InstRec& w = fn.insts[u];
            const Op o = static_cast<Op>(w.opcode);
            if (open[at] && passes(k, at)) continue;
            if (o != Op::A64SetQ && o != Op::A64SetD && o != Op::A64SetS) {
                due[k] = std::min(due[k], at);
                continue;
            }
            int end = at + 1;
            for (; end < n; ++end) {
                const InstRec& r = fn.insts[base + end];
                const Op ro = static_cast<Op>(r.opcode);
                if (reads_quad(r) && r.args[0].imm == w.args[0].imm) break;
                if (ro == Op::A64CallSupervisor || ro == Op::A64ExceptionRaised) break;
            }
            due[k] = std::min(due[k], end);
        }
    }

    // Registers in use at each instruction, its operands and its result together. A pinned guest register is free to read.
    const auto occupies = [&](int k) {
        const InstRec& i = fn.insts[base + k];
        return in_xmm(k) && !(reads_quad(i) && q_pin[i.args[0].imm] >= 0);
    };
    std::vector<int> pressure(n + 1, 0);
    std::vector<int> live = last;
    for (int k = 0; k < n; ++k) {
        if (!occupies(k)) continue;
        for (int p = k; p <= std::min(last[k], n - 1); ++p) ++pressure[p];
    }
    constexpr int kSpillMargin = 3;  // what a longer life may cost: a spill is one store
    int free_regs = 0;
    for (int r = 0; r < 16; ++r) free_regs += xmm_owner[r] == kFree;
    const size_t max_leaves = static_cast<size_t>(std::clamp(free_regs - 2, 1, 4));  // all in registers at once

    // A check after p for the results in `leaves`, or by the operation at p itself. Returns -1 when it is planned,
    // else a result to check first.
    const auto plan = [&](int p, const std::vector<int>& wanted, bool by_itself) {
        std::vector<int> leaves;
        for (const int l : wanted) {
            if (pending(l, p)) leaves.push_back(l);
        }
        if (leaves.empty() && !by_itself) return -1;
        if (leaves.size() > max_leaves) return leaves.front() != p ? leaves.front() : leaves.back();
        std::vector<int> members;
        std::vector<int> walk = leaves;
        if (by_itself) {
            for (int which = 0; which < 3; ++which) walk.push_back(operand(p, which));
            // The third operand of a fused operation
            const InstRec& i = fn.insts[base + p];
            if (infos[p].op == NanOp::Last && i.args[2].kind == 1 && i.args[2].ref >= base) walk.push_back(static_cast<int>(i.args[2].ref - base));
        }
        while (!walk.empty()) {
            const int k = walk.back();
            walk.pop_back();
            if (k < 0 || !pending(k, p) || std::find(members.begin(), members.end(), k) != members.end()) continue;
            members.push_back(k);
            for (int which = 0; which < 3; ++which) walk.push_back(operand(k, which));
        }
        std::sort(members.begin(), members.end());
        if (members.empty()) return -1;
        // Three operands each to keep: with no register left they cost more than the checks they save
        const bool fused = std::any_of(members.begin(), members.end(), [&](int m) {
            return infos[m].op == NanOp::MulAdd || infos[m].op == NanOp::MulSub;
        });
        const int allowed = free_regs + (fused ? 0 : kSpillMargin);
        if (members.size() == 1 && !by_itself && members[0] == p) {
            open[p] = nan_covered[p] = false;  // it has the plain check
            exact_at[p] = p;
            spread();
            return -1;
        }
        // The last result before `limit` to check first, so that less has to wait
        const auto first_of = [&](int limit) {
            int best = -1;
            for (const int m : members) {
                if (m < limit && m != p && IsArithmetic(infos[m].op)) best = m;
            }
            return best;
        };
        // No fewer checks than one for each
        const size_t results = std::count_if(members.begin(), members.end(), makes_nan);
        if (!by_itself && results <= (leaves.size() + 1) / 2) {
            if (const int first = first_of(n); first >= 0) return first;
        }
        if (members.size() > kMaxChain) {
            const int first = first_of(members[kMaxChain / 2 + 1]);
            const int any = first >= 0 ? first : first_of(n);
            if (any >= 0) return any;
        }

        std::vector<std::pair<int, int>> ranges;  // longer lives
        std::vector<int> kept;
        const auto keep = [&](int v) {
            if (std::find(kept.begin(), kept.end(), v) != kept.end()) return true;
            kept.push_back(v);
            if (live[v] > p) return true;
            if (occupies(v)) {
                ranges.push_back({std::max(live[v] + 1, v), p + 1});
                return true;
            }
            const InstRec& i = fn.insts[base + v];
            if (!in_xmm(v) || !reads_quad(i)) return false;
            // Read from its pinned register, unless that is written before the check
            for (int at = live[v] + 1; at <= p; ++at) {
                const InstRec& w = fn.insts[base + at];
                if (IsGuestWrite(w) && GuestQOf(w) == static_cast<int>(i.args[0].imm)) return false;
            }
            return true;
        };
        int blocked = -1;  // the first member with an operand that costs more to keep
        for (const int m : members) {
            for (int which = 0; which < 3; ++which) {
                const int v = operand(m, which);
                if (v >= 0 && !pending(v, p) && !keep(v) && blocked < 0) blocked = m;
            }
        }
        if (!by_itself) {
            for (const int l : leaves) keep(l);
        }
        std::vector<int> more(p + 2, 0);
        int full = -1;
        for (const auto& [from, to] : ranges) {
            for (int at = from; at < to; ++at) ++more[at];
        }
        for (int at = 0; at <= p && full < 0; ++at) {
            if (more[at] && pressure[at] + more[at] > allowed) full = at;
        }
        if (blocked >= 0 || full >= 0) {
            const int first = first_of(blocked >= 0 ? blocked + 1 : full + 1);
            const int any = first >= 0 ? first : first_of(n);
            if (any >= 0) return any;
        }
        for (const auto& [from, to] : ranges) {
            for (int at = from; at < to; ++at) ++pressure[at];
        }
        for (const int v : kept) {
            if (live[v] <= p) {
                live[v] = p + 1;
                users[v].push_back(base + static_cast<u32>(p));  // not folded into its only reader
            }
        }
        NanCheck& check = nan_checks[static_cast<u32>(p)];
        for (const int l : leaves) check.leaves.push_back({base + static_cast<u32>(l), wide[l]});
        for (const int m : members) {
            check.members.push_back(base + static_cast<u32>(m));
            for (const u32 u : users[m]) {
                const InstRec& w = fn.insts[u];
                const Op o = static_cast<Op>(w.opcode);
                if (u > base + static_cast<u32>(p) || (o != Op::A64SetQ && o != Op::A64SetD && o != Op::A64SetS)) continue;
                bool again = false;
                for (u32 at = u + 1; at <= base + static_cast<u32>(p); ++at) {
                    again |= IsGuestWrite(fn.insts[at]) && GuestQOf(fn.insts[at]) == static_cast<int>(w.args[0].imm);
                }
                if (!again) check.guest.push_back({base + static_cast<u32>(m), u});
            }
            nan_covered[m] = true;
        }
        // Another group may have its check here too
        std::sort(check.members.begin(), check.members.end());
        check.members.erase(std::unique(check.members.begin(), check.members.end()), check.members.end());
        // Known exact from here: the checked results, and those whose every element is in one of them
        for (std::vector<int>::reverse_iterator m = members.rbegin(); m != members.rend(); ++m) {
            bool exact = std::find(leaves.begin(), leaves.end(), *m) != leaves.end();
            for (const u32 u : users[*m]) {
                const int at = static_cast<int>(u - base);
                exact |= infos[at].op != NanOp::Lanes && passes(*m, at) &&
                         ((at == p && by_itself) || (exact_at[at] <= p && std::binary_search(members.begin(), members.end(), at)));
            }
            if (!exact) continue;
            open[*m] = false;
            exact_at[*m] = std::min(exact_at[*m], p);
        }
        spread();
        return -1;
    };

    const std::function<void(int, const std::vector<int>&, bool)> settle = [&](int p, const std::vector<int>& leaves, bool by_itself) {
        for (int first = plan(p, leaves, by_itself); first >= 0; first = plan(p, leaves, by_itself)) settle(first, {first}, false);
    };

    std::vector<int> ends;
    for (int k = 0; k < n; ++k) {
        if (open[k] && due[k] < never) ends.push_back(due[k]);
    }
    std::sort(ends.begin(), ends.end());
    ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
    for (const int end : ends) {
        // Not open: the operation there has its own check, which the NaNs of its operands reach
        if (end < n && (infos[end].op == NanOp::Last || makes_nan(end))) {
            bool all = true, any = false;
            for (int k = 0; k < end; ++k) {
                if (!open[k] || due[k] != end) continue;
                any = true;
                all &= passes(k, end);
            }
            if (any && all) settle(end, {}, true);
        }
        int p = -1;
        for (int k = 0; k < std::min(end, n); ++k) {
            if (open[k] && due[k] <= end) p = k;
        }
        if (p < 0) continue;
        std::vector<int> leaves;
        for (int k = 0; k <= p; ++k) {
            if (!open[k] || due[k] > end) continue;
            // Later arithmetic shows the NaNs of its operands
            int leaf = k;
            for (bool again = true; again;) {
                again = false;
                for (const u32 u : users[leaf]) {
                    const int at = static_cast<int>(u - base);
                    if (at <= p && open[at] && infos[at].op != NanOp::Lanes && passes(leaf, at)) {
                        leaf = at;
                        again = true;
                        break;
                    }
                }
            }
            if (std::find(leaves.begin(), leaves.end(), leaf) == leaves.end()) leaves.push_back(leaf);
        }
        settle(p, leaves, false);
    }
    for (int k = 0; k < n; ++k) {
        if (live[k] <= last[k]) continue;
        last[k] = live[k];
        nan_checks[static_cast<u32>(live[k] - 1)].dying.push_back(base + static_cast<u32>(k));
    }
}

// Where the operands of the chain checked at g are now. Null without one, or when another check has it.
std::shared_ptr<OwnCompiler::NanReplay> OwnCompiler::PrepareNanReplay(u32 g, std::function<void()> again) {
    const std::map<u32, NanCheck>::iterator it = nan_checks.find(Pos(g));
    if (it == nan_checks.end() || it->second.leaves.empty() != static_cast<bool>(again)) return nullptr;
    const std::shared_ptr<NanReplay> out = std::make_shared<NanReplay>();
    out->again = std::move(again);
    const std::vector<u32>& members = it->second.members;
    const auto place = [&](u32 v) {
        NanReplay::Place p;
        const Loc& l = L(v);
        if (IsZeroVec(v)) {
            p.kind = NanReplay::Place::Constant;
        } else if (l.xmm >= 0) {
            p.kind = l.xmm_lane == 1 ? NanReplay::Place::XmmHigh : NanReplay::Place::Xmm;
            p.index = l.xmm;
        } else if (l.gpr >= 0) {
            p.kind = NanReplay::Place::Gpr;
            p.index = l.gpr;
        } else if (l.slot >= 0) {
            p.kind = xmm_class[v - base] || (I(v).type & kU128) ? NanReplay::Place::Slot : NanReplay::Place::Slot64;
            p.index = l.slot;
        } else {
            Fail("an operand of a NaN chain is gone");
        }
        return p;
    };
    for (const u32 m : members) {
        const InstRec& i = I(m);
        NanReplay::Step& s = out->steps.emplace_back();
        s.inst = m;
        const NanInfo ci = Classify(i, fma_fz0_used);
        const std::array<int, 3> operands{0, ci.second, ci.third};
        for (size_t k = 0; k < operands.size(); ++k) {
            const int a = operands[k];
            if (a < 0) {
                if (k == 1) s.args[k] = s.args[0];
                continue;
            }
            if (IsImm(i, a)) {
                s.args[k].kind = NanReplay::Place::Constant;
                s.args[k].imm = Imm(i, a);
                continue;
            }
            const std::vector<u32>::const_iterator pos = std::lower_bound(members.begin(), members.end(), Ref(i, a));
            if (pos != members.end() && *pos == Ref(i, a)) {
                s.args[k].kind = NanReplay::Place::Step;
                s.args[k].index = static_cast<s16>(pos - members.begin());
            } else {
                s.args[k] = place(Ref(i, a));
            }
        }
        // An alias reads a pinned register, which no unchecked result reaches, unless it was computed there
        if (L(m).defined && (!L(m).alias || def_xpin[Pos(m)] >= 0)) s.home = place(m);
    }
    for (const auto& [m, write] : it->second.guest) {
        out->guest.push_back({static_cast<int>(std::lower_bound(members.begin(), members.end(), m) - members.begin()), write});
    }
    return out;
}

void OwnCompiler::EmitNanReplay(const NanReplay& replay) {
    const int frame = kReplayBuf + 16 * static_cast<int>(replay.steps.size());
    const auto load = [&](int x, const NanReplay::Place& p) {
        switch (p.kind) {
        case NanReplay::Place::Constant: LoadConstant(X(x), p.imm); break;
        case NanReplay::Place::Step: c.vmovups(X(x), ptr[rsp + kReplayBuf + 16 * p.index]); break;
        case NanReplay::Place::Xmm:
            if (p.index < kReplayRegs) {
                c.vmovups(X(x), ptr[rsp + 16 * p.index]);
            } else {
                c.vmovaps(X(x), X(p.index));
            }
            break;
        case NanReplay::Place::XmmHigh:
            if (p.index < kReplayRegs) {
                c.vmovq(X(x), qword[rsp + 16 * p.index + 8]);
            } else {
                c.vpsrldq(X(x), X(p.index), 8);
            }
            break;
        case NanReplay::Place::Gpr: c.vmovq(X(x), R(p.index)); break;
        case NanReplay::Place::Slot: c.vmovups(X(x), ptr[rsp + frame + 16 * p.index]); break;
        case NanReplay::Place::Slot64: c.vmovq(X(x), qword[rsp + frame + 16 * p.index]); break;
        default: Fail("NaN chain operand"); break;
        }
    };
    c.sub(rsp, frame);
    for (int r = 0; r < kReplayRegs; ++r) c.vmovups(ptr[rsp + 16 * r], X(r));
    if (opts.FloatTraps()) MaskInvalid(true);
    for (size_t k = 0; k < replay.steps.size(); ++k) {
        const NanReplay::Step& s = replay.steps[k];
        const NanInfo info = Classify(I(s.inst), fma_fz0_used);
        for (int n = 0; n < 2; ++n) {
            load(n, s.args[n]);
            // Whatever is above a scalar must raise nothing: the shared code below looks at whole registers
            if (!IsArithmetic(info.op) || info.vec) continue;
            info.wide ? c.vmovq(X(n), X(n)) : c.vinsertps(X(n), X(n), X(n), 0x0E);
        }
        if (info.op == NanOp::MulAdd || info.op == NanOp::MulSub) {
            load(2, s.args[2]);
            c.vmovaps(xmm3, xmm0);
            if (info.op == NanOp::MulSub) {
                info.wide ? c.vfnmadd231sd(xmm3, xmm1, xmm2) : c.vfnmadd231ss(xmm3, xmm1, xmm2);
            } else if (info.vec) {
                info.wide ? c.vfmadd231pd(xmm3, xmm1, xmm2) : c.vfmadd231ps(xmm3, xmm1, xmm2);
            } else {
                info.wide ? c.vfmadd231sd(xmm3, xmm1, xmm2) : c.vfmadd231ss(xmm3, xmm1, xmm2);
            }
            const u64 hinfo = FpHelper::Info(info.op == NanOp::MulSub ? FpHelper::kMulSub : FpHelper::kMulAdd,
                                             info.wide ? 64 : 32, !info.vec) |
                              FpHelper::kHostResult;
            c.push(rdx);
            c.mov(edx, static_cast<u32>(hinfo));
            c.call(nan_fma_thunk);
            c.pop(rdx);
            needs_nan_fma = true;
            used_cpp_call = true;
            if (!info.vec) info.wide ? c.vmovq(xmm2, xmm2) : c.vinsertps(xmm2, xmm2, xmm2, 0x0E);
            c.vmovups(ptr[rsp + kReplayBuf + 16 * static_cast<int>(k)], xmm2);
            continue;
        }
        switch (info.op) {
        case NanOp::Lanes: EmitLanes(I(s.inst), xmm2, xmm0, xmm1); break;
        case NanOp::Neg: case NanOp::Abs:
            c.vpcmpeqd(xmm3, xmm3, xmm3);
            info.wide ? c.vpsllq(xmm3, xmm3, 63) : c.vpslld(xmm3, xmm3, 31);
            info.op == NanOp::Neg ? c.vxorps(xmm2, xmm0, xmm3) : c.vandnps(xmm2, xmm3, xmm0);
            break;
        case NanOp::Add:
            info.vec ? (info.wide ? c.vaddpd(xmm2, xmm0, xmm1) : c.vaddps(xmm2, xmm0, xmm1))
                     : (info.wide ? c.vaddsd(xmm2, xmm0, xmm1) : c.vaddss(xmm2, xmm0, xmm1));
            break;
        case NanOp::Sub:
            info.vec ? (info.wide ? c.vsubpd(xmm2, xmm0, xmm1) : c.vsubps(xmm2, xmm0, xmm1))
                     : (info.wide ? c.vsubsd(xmm2, xmm0, xmm1) : c.vsubss(xmm2, xmm0, xmm1));
            break;
        case NanOp::Mul:
            info.vec ? (info.wide ? c.vmulpd(xmm2, xmm0, xmm1) : c.vmulps(xmm2, xmm0, xmm1))
                     : (info.wide ? c.vmulsd(xmm2, xmm0, xmm1) : c.vmulss(xmm2, xmm0, xmm1));
            break;
        case NanOp::Div:
            info.vec ? (info.wide ? c.vdivpd(xmm2, xmm0, xmm1) : c.vdivps(xmm2, xmm0, xmm1))
                     : (info.wide ? c.vdivsd(xmm2, xmm0, xmm1) : c.vdivss(xmm2, xmm0, xmm1));
            break;
        default:
            info.vec ? (info.wide ? c.vsqrtpd(xmm2, xmm0) : c.vsqrtps(xmm2, xmm0))
                     : (info.wide ? c.vsqrtsd(xmm2, xmm0, xmm0) : c.vsqrtss(xmm2, xmm0, xmm0));
            break;
        }
        if (IsArithmetic(info.op)) {
            c.call(nan_lanes_thunk[info.wide]);
            needs_nan_lanes[info.wide] = true;
        }
        if (!info.vec) info.wide ? c.vmovq(xmm2, xmm2) : c.vinsertps(xmm2, xmm2, xmm2, 0x0E);  // the rest may be read as zero
        c.vmovups(ptr[rsp + kReplayBuf + 16 * static_cast<int>(k)], xmm2);
    }
    // The results that are still live, those saved above in their saved copy
    for (size_t k = 0; k < replay.steps.size(); ++k) {
        const NanReplay::Place& home = replay.steps[k].home;
        const Address from = ptr[rsp + kReplayBuf + 16 * static_cast<int>(k)];
        if (home.kind == NanReplay::Place::Xmm && home.index >= kReplayRegs) {
            c.vmovups(X(home.index), from);
        } else if (home.kind == NanReplay::Place::Xmm || home.kind == NanReplay::Place::Slot) {
            c.vmovups(xmm0, from);
            c.vmovups(ptr[rsp + 16 * home.index + (home.kind == NanReplay::Place::Slot ? frame : 0)], xmm0);
        } else if (home.kind != NanReplay::Place::None) {
            Fail("NaN chain result");
        }
    }
    for (const auto& [step, write] : replay.guest) {
        const u32 q = static_cast<u32>(Imm(I(write), 0));
        const Address from = ptr[rsp + kReplayBuf + 16 * step];
        switch (static_cast<Op>(I(write).opcode)) {
        case Op::A64SetS: c.vmovss(xmm0, from); break;
        case Op::A64SetD: c.vmovsd(xmm0, from); break;
        default: c.vmovups(xmm0, from); break;
        }
        if (q_pin[q] < 0) {
            c.vmovups(ptr[r15 + kStV + 16 * q], xmm0);
        } else if (q_pin[q] < kReplayRegs) {
            c.vmovups(ptr[rsp + 16 * q_pin[q]], xmm0);
        } else {
            c.vmovaps(X(q_pin[q]), xmm0);
        }
    }
    for (int r = 0; r < kReplayRegs; ++r) c.vmovups(X(r), ptr[rsp + 16 * r]);
    c.add(rsp, frame);
    if (replay.again) replay.again();
    if (opts.FloatTraps()) MaskInvalid(false);
}

// ---- operations that keep being invalid ----------------------------------------------------------

OwnCompiler::FloatTrap OwnCompiler::FloatTrapOf(const InstRec& i) {
    switch (static_cast<Op>(i.opcode)) {
    case Op::FPSingleToFixedS32: case Op::FPSingleToFixedS64: case Op::FPSingleToFixedU32: case Op::FPSingleToFixedU64:
    case Op::FPDoubleToFixedS32: case Op::FPDoubleToFixedS64: case Op::FPDoubleToFixedU32: case Op::FPDoubleToFixedU64:
    case Op::FPVectorToSignedFixed32: case Op::FPVectorToUnsignedFixed32:
        return FloatTrap::Convert;
    case Op::FPVectorGreater32: case Op::FPVectorGreater64: case Op::FPVectorGreaterEqual32: case Op::FPVectorGreaterEqual64:
        return FloatTrap::Compare;
    case Op::FPCompare32: case Op::FPCompare64:
        return i.nargs > 2 && i.args[2].kind == 2 && i.args[2].imm != 0 ? FloatTrap::Compare : FloatTrap::None;
    case Op::FPRecipStepFused32: case Op::FPRecipStepFused64: case Op::FPVectorRecipStepFused32: case Op::FPVectorRecipStepFused64:
    case Op::FPRSqrtStepFused32: case Op::FPVectorRSqrtStepFused32:
        return FloatTrap::Operands;
    default: {
        const NanOp op = Classify(i.opcode, true).op;
        return IsArithmetic(op) || op == NanOp::Last ? FloatTrap::Operands : FloatTrap::None;
    }
    }
}

// The code since `begin` may raise an invalid operation for g
void OwnCompiler::RecordFloat(u32 g, size_t begin) {
    if (!opts.FloatTraps() || c.getSize() == begin) return;
    NxCpu::Aot::Fault::Site site{};
    site.kind = NxCpu::Aot::Fault::Float;
    site.host_offset = static_cast<u32>(begin);
    site.resume_offset = static_cast<u32>(c.getSize());
    site.id = FloatSite(g) | (FloatChecked(g) ? NxCpu::Aot::Fault::kSiteChecked : 0);
    float_records.push_back(site);
}

std::vector<NxCpu::Aot::Fault::Site> OwnCompiler::TakeTrapSites() {
    trap_records.insert(trap_records.end(), float_records.begin(), float_records.end());
    std::stable_sort(trap_records.begin(), trap_records.end(), [](const NxCpu::Aot::Fault::Site& a, const NxCpu::Aot::Fault::Site& b) {
        return a.host_offset < b.host_offset;
    });
    return std::move(trap_records);
}

// The exception flags stay. pad_tail tells that the exception is masked.
void OwnCompiler::MaskInvalid(bool mask) {
    const Address mxcsr = dword[r15 + offsetof(AotGuestState, pad_tail)];
    c.vstmxcsr(mxcsr);
    mask ? c.or_(mxcsr, NxCpu::Aot::Fault::kMxcsrInvalidMask) : c.and_(mxcsr, ~NxCpu::Aot::Fault::kMxcsrInvalidMask);
    c.vldmxcsr(mxcsr);
}

// Before an operation whose exceptions cost too much. If its operands can make it invalid, it runs with
// the exception masked and its result is looked at, as without traps.
void OwnCompiler::EmitFloatTest(u32 g) {
    const InstRec& i = I(g);
    const Op o = static_cast<Op>(i.opcode);
    const FloatTrap trap = FloatTrapOf(i);
    const size_t begin = c.getSize();
    if (mask_reg >= 0) DropMask();
    locked_gpr = locked_xmm = 0;
    Label cold, back;
    if (trap == FloatTrap::Compare) {
        const Xmm a = ArgXmm(i, 0), b = ArgXmm(i, 1);
        if (i.type & kU128) {
            const Xmm t = ScratchXmm();
            const bool wide = o == Op::FPVectorGreater64 || o == Op::FPVectorGreaterEqual64;
            wide ? c.vcmpunordpd(t, a, b) : c.vcmpunordps(t, a, b);
            c.vptest(t, t);
            c.jnz(cold, CodeGenerator::T_NEAR);
        } else {
            o == Op::FPCompare64 ? c.vucomisd(a, b) : c.vucomiss(a, b);
            c.jp(cold, CodeGenerator::T_NEAR);
        }
        c.L(back);
        quiet_compare[Pos(g)] = true;
        deferred.push_back([this, cold, back]() mutable {
            c.L(cold);
            c.or_(dword[r15 + offsetof(AotGuestState, fpsr)], 1);  // the flag that the comparison would raise
            c.jmp(back, CodeGenerator::T_NEAR);
        });
        RecordFloat(g, begin);
        FreeScratch();
        return;
    }
    // Compared as integers, the upper half of a double. The lanes that a scalar does not have are zero.
    bool wide = false, vec = (i.type & kU128) != 0;
    int operands = 2;
    u32 limit = 0;  // of the magnitude
    if (trap == FloatTrap::Convert) {
        wide = o == Op::FPDoubleToFixedS32 || o == Op::FPDoubleToFixedS64 || o == Op::FPDoubleToFixedU32 || o == Op::FPDoubleToFixedU64;
        vec = o == Op::FPVectorToSignedFixed32 || o == Op::FPVectorToUnsignedFixed32;
        const bool narrow = vec || o == Op::FPSingleToFixedS32 || o == Op::FPDoubleToFixedS32;
        const int power = (narrow ? 31 : 63) - static_cast<int>(i.args[1].imm);
        limit = wide ? static_cast<u32>(1023 + power) << 20 : static_cast<u32>(std::min(127 + power, 255)) << 23;
        operands = 1;
    } else {
        const NanInfo info = Classify(i.opcode, true);
        wide = info.wide || o == Op::FPRecipStepFused64 || o == Op::FPVectorRecipStepFused64;
        limit = wide ? 0x7FF00000u : 0x7F800000u;
        operands = i.nargs > 2 && i.args[2].kind == 1 && (info.op == NanOp::MulAdd || info.op == NanOp::MulSub) ? 3
                   : info.op == NanOp::Sqrt ? 1 : 2;
    }
    const auto constant = [&](u32 v) {
        const u64 bits = wide ? u64{v} << 32 : vec ? u64{v} << 32 | v : v;
        return ptr[rip + (vec ? vector_constants : scalar_constants)[bits]];
    };
    const NanOp op = Classify(i.opcode, true).op;
    const Xmm most = ScratchXmm();
    for (int k = 0; k < operands; ++k) {
        const Xmm x = ArgXmm(i, k);
        const Xmm magnitude = k == 0 ? most : ScratchXmm();
        c.vpand(magnitude, x, constant(0x7FFFFFFFu));
        if (op == NanOp::Div && k == 1) {
            const Xmm zero = ScratchXmm();
            c.vmovdqa(zero, constant(wide ? 0x00100000u : 0x00800000u));
            c.vpcmpgtd(zero, zero, magnitude);  // a divisor of zero, or flushed to it
            c.vpsrld(zero, zero, 1);            // above every limit
            c.vpmaxsd(magnitude, magnitude, zero);
        }
        if (op == NanOp::Sqrt) {
            const Xmm negative = ScratchXmm();
            c.vpand(negative, x, constant(0x80000000u));
            c.vpsrld(negative, negative, 1);
            c.vpcmpgtd(negative, negative, constant(0));
            c.vpsrld(negative, negative, 1);
            c.vpmaxsd(magnitude, magnitude, negative);
        }
        if (k != 0) c.vpmaxsd(most, most, magnitude);
        locked_xmm = 1u << most.getIdx();
        for (int r = 0; r < 16; ++r) {
            if (r != most.getIdx() && xmm_owner[r] == kScratchOwner) xmm_owner[r] = kFree;
        }
    }
    c.vpcmpgtd(most, most, constant(limit - 1));
    c.vptest(most, most);
    c.jnz(cold, CodeGenerator::T_NEAR);
    c.L(back);
    deferred.push_back([this, cold, back]() mutable {
        c.L(cold);
        MaskInvalid(true);
        c.jmp(back, CodeGenerator::T_NEAR);
    });
    FreeScratch();
    locked_gpr = locked_xmm = 0;
}

void OwnCompiler::EmitFloatTestEnd() {
    Label masked, back;
    JumpIfMasked(masked);
    c.L(back);
    deferred.push_back([this, masked, back]() mutable {
        c.L(masked);
        MaskInvalid(false);
        c.jmp(back, CodeGenerator::T_NEAR);
    });
}

// After the operation g: the check that its block plans there, then the values that it kept
void OwnCompiler::FinishNanCheck(u32 g) {
    const std::map<u32, NanCheck>::iterator it = nan_checks.find(Pos(g));
    if (it == nan_checks.end()) return;
    const NanCheck& check = it->second;
    if (!check.leaves.empty()) {
        Label cold, back;
        // Everything in registers first: the cold code finds the values where they are at every jump
        struct Leaf {
            Xmm reg;
            bool scalar, wide;
        };
        std::vector<Leaf> regs;
        locked_gpr = locked_xmm = 0;
        for (const auto& [v, wide] : check.leaves) {
            // 64 bits taken out of a vector of floats hold two of them
            const bool two = !wide && I(v).opcode == O(Op::VectorGetElement64);
            regs.push_back({ValXmm(v), (I(v).type & kU128) == 0 && !two, wide});
        }
        std::stable_sort(regs.begin(), regs.end(), [](const Leaf& x, const Leaf& y) { return 2 * x.scalar + x.wide < 2 * y.scalar + y.wide; });
        Xmm t;
        if (!regs.front().scalar) t = ScratchXmm();
        for (size_t k = 0; k < regs.size(); ++k) {
            const Leaf& x = regs[k];
            const bool pair = k + 1 < regs.size() && regs[k + 1].scalar == x.scalar && regs[k + 1].wide == x.wide;
            const Xmm& y = regs[k + pair].reg;
            k += pair;
            if (x.scalar) {
                x.wide ? c.vucomisd(x.reg, y) : c.vucomiss(x.reg, y);
                c.jp(cold, CodeGenerator::T_NEAR);
            } else {
                x.wide ? c.vcmpunordpd(t, x.reg, y) : c.vcmpunordps(t, x.reg, y);
                c.vptest(t, t);
                c.jnz(cold, CodeGenerator::T_NEAR);
            }
        }
        c.L(back);
        deferred.push_back([this, cold, back, replay = PrepareNanReplay(g, nullptr)]() mutable {
            ColdNan(cold, replay);
            c.jmp(back, CodeGenerator::T_NEAR);
        });
        FreeScratch();
    }
    for (const u32 v : check.dying) {
        if (L(v).defined) FreeValue(v);
    }
}

// d = the lanes of a, and of b for the operations with two vectors. d is another register.
void OwnCompiler::EmitLanes(const InstRec& i, const Xmm& d, const Xmm& a, const Xmm& b) {
    const auto imm = [&](int arg) { return static_cast<u8>(i.args[arg].imm); };
    switch (static_cast<Op>(i.opcode)) {
    case Op::VectorGetElement32: c.vinsertps(d, a, a, static_cast<u8>(imm(1) << 6 | 0x0E)); break;
    case Op::VectorGetElement64: imm(1) ? c.vpsrldq(d, a, 8) : c.vmovq(d, a); break;
    case Op::VectorSetElement32: c.vinsertps(d, a, b, static_cast<u8>(imm(1) << 4)); break;
    case Op::VectorSetElement64: imm(1) ? c.vmovlhps(d, a, b) : c.vmovsd(d, a, b); break;
    case Op::VectorBroadcast32: c.vpshufd(d, a, 0); break;
    case Op::VectorBroadcast64: c.vpshufd(d, a, 0x44); break;
    case Op::VectorBroadcastLower32:
        c.vpshufd(d, a, 0);
        c.vmovq(d, d);
        break;
    case Op::VectorBroadcastElement32: c.vpshufd(d, a, static_cast<u8>(imm(1) * 0x55)); break;
    case Op::VectorBroadcastElement64: c.vpshufd(d, a, imm(1) ? 0xEE : 0x44); break;
    case Op::VectorBroadcastElementLower32:
        c.vpshufd(d, a, static_cast<u8>(imm(1) * 0x55));
        c.vmovq(d, d);
        break;
    case Op::VectorInterleaveLower32: c.vpunpckldq(d, a, b); break;
    case Op::VectorInterleaveLower64: c.vpunpcklqdq(d, a, b); break;
    case Op::VectorInterleaveUpper32: c.vpunpckhdq(d, a, b); break;
    case Op::VectorInterleaveUpper64: c.vpunpckhqdq(d, a, b); break;
    case Op::VectorExtract: c.vpalignr(d, b, a, static_cast<u8>(i.args[2].imm / 8)); break;
    case Op::VectorExtractLower:
        c.vpunpcklqdq(d, a, b);
        c.vpsrldq(d, d, static_cast<u8>(i.args[2].imm / 8));
        c.vmovq(d, d);
        break;
    case Op::VectorRotateWholeVectorRight: c.vpalignr(d, a, a, static_cast<u8>(i.args[1].imm / 8)); break;
    case Op::VectorReverseElementsInLongGroups32: c.vpshufd(d, a, 0xB1); break;
    case Op::VectorDeinterleaveEven32: c.vshufps(d, a, b, 0x88); break;
    case Op::VectorDeinterleaveOdd32: c.vshufps(d, a, b, 0xDD); break;
    case Op::VectorTranspose32:
        c.vshufps(d, a, b, imm(2) ? 0xDD : 0x88);
        c.vpshufd(d, d, 0xD8);
        break;
    case Op::VectorTranspose64: c.vshufpd(d, a, b, imm(2) ? 3 : 0); break;
    case Op::VectorZeroUpper: case Op::ZeroExtendLongToQuad: c.vmovq(d, a); break;
    default: Fail("lane operation"); break;
    }
}

// xmm2 = xmm0 op xmm1, with the ARM value in its NaN lanes: the first signalling operand made quiet,
// else the first quiet one, else the default NaN. x86 takes the first NaN operand, and the NaN that
// an operation makes itself is negative. Uses xmm3 and xmm4.
void OwnCompiler::EmitNanLanesThunk(bool wide) {
    const auto unordered = [&](const Xmm& out, const Xmm& x, const Xmm& y) {
        wide ? c.vcmpunordpd(out, x, y) : c.vcmpunordps(out, x, y);
    };
    const auto left = [&](const Xmm& out, const Xmm& in, u8 count) {
        wide ? c.vpsllq(out, in, count) : c.vpslld(out, in, count);
    };
    const u8 to_sign = wide ? 12 : 9;  // from the quiet bit
    c.align(16);
    c.L(nan_lanes_thunk[wide]);
    unordered(xmm3, xmm0, xmm1);
    unordered(xmm4, xmm2, xmm2);
    c.vandnps(xmm3, xmm3, xmm4);
    left(xmm3, xmm3, wide ? 63 : 31);
    c.vxorps(xmm2, xmm2, xmm3);  // made here
    unordered(xmm3, xmm0, xmm0);
    c.vandps(xmm3, xmm3, xmm0);
    left(xmm3, xmm3, to_sign);  // sign: xmm0 is quiet
    unordered(xmm4, xmm1, xmm1);
    c.vandnps(xmm4, xmm1, xmm4);
    left(xmm4, xmm4, to_sign);  // sign: xmm1 is signalling
    c.vandps(xmm3, xmm3, xmm4);
    c.vpcmpeqd(xmm4, xmm4, xmm4);
    if (wide) {
        c.vpsrlq(xmm4, xmm4, 63);
        c.vpsllq(xmm4, xmm4, 51);
    } else {
        c.vpsrld(xmm4, xmm4, 31);
        c.vpslld(xmm4, xmm4, 22);
    }
    c.vorps(xmm4, xmm4, xmm1);
    wide ? c.vblendvpd(xmm2, xmm2, xmm4, xmm3) : c.vblendvps(xmm2, xmm2, xmm4, xmm3);
    c.ret();
}

// Cold FMA replay helper for EmitNanReplay: xmm0=a, xmm1=b, xmm2=c, xmm3=host_res, edx=FpHelper::Info -> xmm2.
// Called after `push rdx` inside EmitNanReplay (frame%16==0), so on entry rsp%16 == (zero_frame ? 8 : 0).
void OwnCompiler::EmitNanFmaThunk() {
    c.align(16);
    c.L(nan_fma_thunk);
    const int sub_sz = ColdSub();
    c.sub(rsp, sub_sz);
    for (int k = 0; k < 7; ++k) {
        c.mov(qword[rsp + kGprSave + 8 * k], R(kVolatileGpr[k]));
    }
    c.vmovups(ptr[rsp + kXmmSave + 16 * 5], xmm5);
    SaveEvexPins();
    c.vmovups(ptr[rsp + kNanBuf + 0], xmm0);
    c.vmovups(ptr[rsp + kNanBuf + 16], xmm1);
    c.vmovups(ptr[rsp + kNanBuf + 32], xmm2);
    c.vmovups(ptr[rsp + kNanBuf + 48], xmm3);
    c.lea(rcx, ptr[rsp + kNanBuf]);
    c.mov(qword[rsp + kArg5], rdx);
    c.xor_(edx, edx);
    c.xor_(r8d, r8d);
    c.xor_(r9d, r9d);
    c.call(qword[r15 + kStNan]);
    c.vmovups(xmm2, ptr[rsp + kNanBuf + 48]);
    c.vmovups(xmm5, ptr[rsp + kXmmSave + 16 * 5]);
    RestoreEvexPins();
    for (int k = 0; k < 7; ++k) {
        c.mov(R(kVolatileGpr[k]), qword[rsp + kGprSave + 8 * k]);
    }
    c.add(rsp, sub_sz);
    c.ret();
}

}  // namespace NxCpu::Aot::Internal::X64
#endif
