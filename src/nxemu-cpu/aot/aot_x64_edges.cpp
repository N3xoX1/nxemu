// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest state written where it is needed. A register or the flags that one successor of a block overwrites
// before anything reads them are written on the way to the other successor only, or by the poll that
// interrupts a loop. A loop then keeps its results in host registers and pays for them once, at its exit.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

namespace NxCpu::Aot::Internal::X64 {

// Runs once `last` is known and before anything relies on it: the values live until the end of the block
void OwnCompiler::PlanEdgeWrites(size_t bi) {
    const BlockRec& b = fn.blocks[bi];
    const u32 n = b.num_insts;
    edge_sets.clear();
    edge_flags_op = -1;
    edge_flags_needed = 0;
    skip_set.assign(n, false);
    kept_for_edge.assign(n, false);
    if (host_entry) return;
    const BlockKind kind = static_cast<BlockKind>(b.kind);
    const int loop = LoopPollEdge(bi);
    if ((sink_live0 && sink_live1) || (loop == 0 && sink_live0) || (loop == 1 && sink_live1)) return;  // Terminal needs rax and rcx
    const int count = kind == BlockKind::Cond || kind == BlockKind::CheckBit ? 2 : kind == BlockKind::Jump && loop == 0 ? 1 : 0;
    if (!count) return;
    int t[2] = {-1, -1};
    for (int s = 0; s < count; ++s) {
        t[s] = block_of_pc_index[bi * 2 + s];
        if (t[s] < 0) return;
    }
    // The write must leave the hot path: to the poll of a loop, to its exit, or to the way that falls through
    const auto pays = [&](u32 needed) {
        if (needed == (1u << count) - 1 || (loop >= 0 && (needed >> loop & 1))) return false;
        for (int s = 0; s < count; ++s) {
            if (!(needed >> s & 1)) continue;
            const bool falls = t[s] == next_emitted_block[bi] && !back_edge[bi * 2 + s] && BlockRegion(bi) == BlockRegion(static_cast<size_t>(t[s]));
            const bool leaves = blk_in_loop[bi] && blk_in_loop[t[s ^ 1]] && !blk_in_loop[t[s]];
            if (!falls && !leaves && (loop < 0 || s == loop) && !fn.blocks[t[s]].cold) return false;
        }
        return true;
    };
    const int end = static_cast<int>(n);
    const auto use = [&](const ArgRec& a) {
        if (a.kind == 1 && a.ref >= base && a.ref < base + n) last[a.ref - base] = end;
    };
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        if (!IsGuestWrite(i)) continue;
        const int g = GuestGprOf(i), q = GuestQOf(i);
        if (g >= 0 ? gpr_pin[g] >= 0 || gpr_xmm_pin[g] >= 0 : q < 0 || q_pin[q] >= 0) continue;
        u32 needed = 0;
        for (int s = 0; s < count; ++s) {
            const u8 unread = (s == loop ? InstUnreadPastPoll : InstUnreadPast) << s;
            if (!(i.flags & unread)) needed |= 1u << s;
        }
        if (!pays(needed)) continue;
        const ArgRec& v = WrittenValue(i);
        if (v.kind == 1 && (v.ref < base || v.ref >= base + n)) continue;
        if (v.kind == 1 && last[v.ref - base] < end) kept_for_edge[v.ref - base] = true;
        use(v);
        skip_set[k] = true;
        edge_sets.push_back({base + k, needed});
    }

    // The flags of an operation that does not decide the branch, or that Terminal cannot save: a float comparison,
    // or one of several (BranchStep)
    if (sink_term_nzcv || sink_jump_nzcv || (kind == BlockKind::Cond && fuse_term_src < 0)) return;
    u32 needed = 0;
    for (int s = 0; s < count; ++s) {
        if (flags_live_in[t[s]] || (back_edge[bi * 2 + s] && s != loop)) needed |= 1u << s;
    }
    const bool compared = kind == BlockKind::Cond && (!branch_steps.empty() || SrcOf(fuse_term_op) == Src::FpCmp);
    if (!compared && !pays(needed)) return;
    for (u32 k = n; k-- > 0;) {
        const InstRec& i = fn.insts[base + k];
        const Op o = static_cast<Op>(i.opcode);
        if (o == Op::ConditionalSelect32 || o == Op::ConditionalSelect64 || o == Op::ConditionalSelectNZCV) {
            if (nzcv_src[k] >= 0) return;
        }
        if (o == Op::A64GetNZCVRaw || o == Op::A64GetCFlag || o == Op::A64SetNZCVRaw || o == Op::A64CallSupervisor || o == Op::A64ExceptionRaised) return;
        if (o != Op::A64SetNZCV) continue;
        if (!live_after[k] || i.args[0].kind != 1 || i.args[0].ref < base) return;
        const InstRec& flags = fn.insts[i.args[0].ref];
        if (compared) {
            const u32 at = flags.opcode == O(Op::ConditionalSelectNZCV) && flags.args[1].kind == 1 ? flags.args[1].ref : i.args[0].ref;
            const u32 op = fn.insts[at].opcode == O(Op::GetNZCVFromOp) ? fn.insts[at].args[0].ref : at;
            const bool chained = flags.opcode == O(Op::ConditionalSelectNZCV);
            if (chained == !branch_steps.empty() && op == static_cast<u32>(fuse_term_src)) {
                use(fuse_term_op.args[0]);
                use(fuse_term_op.args[1]);
                live_after[k] = false;
                edge_flags_op = fuse_term_src;
                edge_flags_inst = fuse_term_op;
                edge_flags_needed = needed;
                return;
            }
            if (!pays(needed)) return;
        }
        if (flags.opcode != O(Op::GetNZCVFromOp) || flags.args[0].kind != 1 || flags.args[0].ref < base) return;
        const InstRec& op = fn.insts[flags.args[0].ref];
        const Src src = SrcOf(op);
        if (src != Src::Sub && src != Src::Add && op.opcode != O(Op::And32) && op.opcode != O(Op::And64)) return;
        for (int a = 0; a < 2; ++a) {
            if (op.args[a].kind == 1 && op.args[a].ref < base) return;
        }
        use(op.args[0]);
        use(op.args[1]);
        live_after[k] = false;
        edge_flags_op = static_cast<s32>(flags.args[0].ref);
        edge_flags_inst = op;
        edge_flags_needed = needed;
        return;
    }
}

bool OwnCompiler::EdgeReads(u32 v) const {
    const auto is = [v](const ArgRec& a) { return a.kind == 1 && a.ref == v; };
    if (edge_flags_op >= 0 && (is(edge_flags_inst.args[0]) || is(edge_flags_inst.args[1]))) return true;
    return std::any_of(edge_sets.begin(), edge_sets.end(), [&](const std::pair<u32, u32>& e) { return is(WrittenValue(I(e.first))); });
}

// Where value v is at the end of a block, and how many of its low bits can be set
OwnCompiler::EdgeWrites::Place OwnCompiler::PlaceOf(const ArgRec& arg) {
    using Place = EdgeWrites::Place;
    Place p;
    if (arg.kind != 1 || IsZeroVec(arg.ref)) {
        p.kind = Place::Constant;
        p.imm = arg.kind != 1 ? arg.imm : 0;
        return p;
    }
    const u32 v = arg.ref - base;
    const Loc& l = L(arg.ref);
    const bool vec = xmm_class[v] || (I(arg.ref).type & kU128);
    p.bits = vec ? xmm_zext_bits[v] : zext_bits[v];
    if (l.xmm >= 0) {
        p.kind = l.xmm_lane ? Place::XmmHigh : Place::Xmm;
        p.index = l.xmm;
        if (!vec) p.bits = 128;  // a register pinned in a vector: nothing is known of the rest
    } else if (l.gpr >= 0) {
        p.kind = Place::Gpr;
        p.index = l.gpr;
    } else if (l.slot >= 0) {
        p.kind = Place::Slot;
        p.index = l.slot;
    } else {
        Fail("a value kept for the end of a block is gone");
    }
    return p;
}

// At the end of block bi, once nothing more is allocated in it. Null: nothing to write
// flags: what the flags are on this way, instead of those of edge_flags_op
std::shared_ptr<OwnCompiler::EdgeWrites> OwnCompiler::CaptureEdgeWrites(size_t bi, std::optional<u32> flags) {
    if (edge_sets.empty() && edge_flags_op < 0) return nullptr;
    const std::shared_ptr<EdgeWrites> out = std::make_shared<EdgeWrites>();
    for (const auto& [g, needed] : edge_sets) {
        const InstRec& i = I(g);
        const int r = GuestGprOf(i);
        out->sets.push_back({i.opcode, r >= 0 ? GprOffset(r) : kStV + 16 * GuestQOf(i), needed, PlaceOf(WrittenValue(i))});
    }
    if (edge_flags_op >= 0) {
        out->flags_needed = edge_flags_needed;
        if (flags) {
            out->constant = flags;
        } else {
            out->flags = edge_flags_inst.opcode;
            // Terminal has just compared: the registers still hold the operands
            out->flags_live = edge_flags_op == fuse_term_src && term_places_live;
            const bool floating = SrcOf(edge_flags_inst) == Src::FpCmp;
            out->a = floating ? term_places[0] : PlaceOf(edge_flags_inst.args[0]);
            out->b = floating ? term_places[1] : PlaceOf(edge_flags_inst.args[1]);
        }
        for (int s = 0; s < 2; ++s) {
            const int t = block_of_pc_index[bi * 2 + s];
            out->arm[s] = t >= 0 && flags_read_in[t];
        }
    }
    for (int k = 0; k < 7; ++k) {
        if (gpr_owner[kVolatileGpr[k]] == kFree) out->free_gpr = kVolatileGpr[k];
    }
    for (int k = 0; k < 16; ++k) {
        if (xmm_owner[k] == kFree) {
            out->free_xmm = k;
            break;
        }
    }
    return out;
}

// Keeps the host flags. False: the value needs rax
bool OwnCompiler::EmitEdgeSet(const EdgeWrites& w, const EdgeWrites::Set& set) {
    using Place = EdgeWrites::Place;
    const Op o = static_cast<Op>(set.op);
    const Place& v = set.from;
    const Address to = ptr[r15 + set.offset], low = qword[r15 + set.offset], high = qword[r15 + set.offset + 8];
    const int bits = o == Op::A64SetW || o == Op::A64SetS ? 32 : o == Op::A64SetQ ? 128 : 64;
    if (o == Op::A64SetX || o == Op::A64SetW || o == Op::A64SetSP) {
        const bool whole = bits == 64 || v.bits <= 32;
        if (v.kind == Place::Constant) {
            const u64 value = bits == 32 ? static_cast<u32>(v.imm) : v.imm;
            if (static_cast<s64>(value) != static_cast<s32>(value)) return false;
            c.mov(low, value);  // sign extended
        } else if (v.kind == Place::Gpr && (whole || w.free_gpr >= 0)) {
            if (!whole) {
                c.mov(R(w.free_gpr).cvt32(), R(v.index).cvt32());
                used_host_gpr_mask |= static_cast<uint16_t>(1u << w.free_gpr);
            }
            c.mov(low, R(whole ? v.index : w.free_gpr));
        } else if (v.kind == Place::Gpr) {
            c.mov(dword[r15 + set.offset], R(v.index).cvt32());
            c.mov(dword[r15 + set.offset + 4], 0);
        } else if (v.kind == Place::Xmm && whole) {
            c.vmovq(low, X(v.index));
        } else {
            return false;
        }
        return true;
    }
    if (v.kind == Place::Xmm && v.bits <= bits) {
        c.vmovups(to, X(v.index));
        return true;
    }
    if (w.free_xmm < 0 || v.kind == Place::XmmHigh || (v.kind == Place::Constant && v.imm)) {
        if (v.kind == Place::Gpr) {  // not later: it may be in rax
            bits == 32 ? c.mov(dword[r15 + set.offset], R(v.index).cvt32()) : c.mov(low, R(v.index));
        } else if (v.kind == Place::Xmm) {
            bits == 32 ? c.vmovd(dword[r15 + set.offset], X(v.index)) : c.vmovq(low, X(v.index));
        } else {
            return false;
        }
        if (bits == 32) c.mov(dword[r15 + set.offset + 4], 0);
        c.mov(high, 0);
        return true;
    }
    const Xmm t = X(w.free_xmm);
    used_host_xmm_mask |= static_cast<uint16_t>(1u << w.free_xmm);
    const Address slot = ptr[rsp + 16 * v.index];
    if (v.kind == Place::Constant) {
        c.vxorps(t, t, t);
    } else if (v.kind == Place::Gpr) {
        bits == 32 ? c.vmovd(t, R(v.index).cvt32()) : c.vmovq(t, R(v.index));
    } else if (v.kind == Place::Slot) {
        bits == 32 ? c.vmovd(t, dword[rsp + 16 * v.index]) : bits == 64 ? c.vmovq(t, qword[rsp + 16 * v.index]) : c.vmovups(t, slot);
    } else {
        bits == 32 ? c.vinsertps(t, X(v.index), X(v.index), 0x0E) : c.vmovq(t, X(v.index));
    }
    c.vmovups(to, t);
    return true;
}

// On the way to successor s, or to the poll of the loop it closes. `pack` saves the host flags, in rax
void OwnCompiler::EmitEdgeWrites(const EdgeWrites* w, int s, bool poll, const std::function<void()>& pack) {
    using Place = EdgeWrites::Place;
    std::vector<const EdgeWrites::Set*> late;
    if (w) {
        for (const EdgeWrites::Set& set : w->sets) {
            if ((poll || (set.needed >> s & 1)) && !EmitEdgeSet(*w, set)) late.push_back(&set);
        }
    }
    if (pack) pack();
    if (!w) return;
    // rax and rcx are free from here, but for the operands of the comparison
    const auto load = [&](const Reg64& to, const Place& p) {
        switch (p.kind) {
        case Place::Constant: c.mov(to, p.imm); break;
        case Place::Gpr: c.mov(to, R(p.index)); break;
        case Place::Xmm: c.vmovq(to, X(p.index)); break;
        case Place::XmmHigh: c.vpextrq(to, X(p.index), 1); break;
        case Place::Slot: c.mov(to, qword[rsp + 16 * p.index]); break;
        }
    };
    const bool owed = poll || (w->flags_needed >> s & 1);
    if (w->constant && owed) c.mov(dword[r15 + kStNZCV], *w->constant);
    if (w->flags == O(Op::FPCompare32) || w->flags == O(Op::FPCompare64)) {
        const bool wide = w->flags == O(Op::FPCompare64);
        if (owed && !w->flags_live) {
            if (w->b.kind == Place::Constant) {
                const Label& at = float_constants[w->b.imm];
                wide ? c.vucomisd(X(w->a.index), qword[rip + at]) : c.vucomiss(X(w->a.index), dword[rip + at]);
            } else {
                wide ? c.vucomisd(X(w->a.index), X(w->b.index)) : c.vucomiss(X(w->a.index), X(w->b.index));
            }
        }
        if (owed) PackFloatFlags(w->arm[s]);
    } else if (w->flags && owed && w->flags_live) {
        PackFlags(nullptr, w->flags == O(Op::Sub32) || w->flags == O(Op::Sub64), false, true, w->arm[s]);
    } else if (w->flags && owed) {
        const Op o = static_cast<Op>(w->flags);
        const bool wide = o == Op::Sub64 || o == Op::Add64 || o == Op::And64;
        const bool sub = o == Op::Sub32 || o == Op::Sub64, logic = o == Op::And32 || o == Op::And64;
        const bool imm = w->b.kind == Place::Constant && (!wide || static_cast<s64>(w->b.imm) == static_cast<s32>(w->b.imm));
        const auto holds = [&](const Place& p, const Reg64& r) { return p.kind == Place::Gpr && p.index == r.getIdx(); };
        const bool in_place = w->a.kind == Place::Gpr && (sub || logic);
        const Reg64 a = in_place ? R(w->a.index) : holds(w->b, rax) ? rcx : rax;
        if (!in_place) load(a, w->a);
        const Reg64 b = w->b.kind == Place::Gpr ? R(w->b.index) : a.getIdx() == rax.getIdx() ? rcx : rax;
        if (!imm && w->b.kind != Place::Gpr) load(b, w->b);
        const auto emit = [&](const auto& x, const auto& y) {
            sub ? c.cmp(x, y) : logic ? c.test(x, y) : c.add(x, y);
        };
        if (imm) {
            wide ? emit(a, static_cast<u32>(w->b.imm)) : emit(a.cvt32(), static_cast<u32>(w->b.imm));
        } else {
            wide ? emit(a, b) : emit(a.cvt32(), b.cvt32());
        }
        PackFlags(nullptr, sub, logic, true, w->arm[s]);
    }
    for (const EdgeWrites::Set* set : late) {
        const Op o = static_cast<Op>(set->op);
        load(rax, set->from);
        if (o == Op::A64SetW || o == Op::A64SetS) c.mov(eax, eax);
        c.mov(qword[r15 + set->offset], rax);
        if (o == Op::A64SetX || o == Op::A64SetW || o == Op::A64SetSP) continue;
        if (o == Op::A64SetQ && set->from.kind == Place::Slot) {
            c.mov(rax, qword[rsp + 16 * set->from.index + 8]);
            c.mov(qword[r15 + set->offset + 8], rax);
        } else {
            c.mov(qword[r15 + set->offset + 8], 0);
        }
    }
}

}  // namespace NxCpu::Aot::Internal::X64
#endif
