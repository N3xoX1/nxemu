// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Per-block liveness, alias analysis, address folding, and peephole/memory-pair fusion passes.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"
#include "dynarmic/ir/acc_type.h"

namespace NxCpu::Aot::Internal::X64 {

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
    arm_flags.assign(n, false);
    flags_written = false;
    alias_ok.assign(n, false);
    pseudo_of.assign(n, {});
    std::fill(std::begin(gpr_owner), std::end(gpr_owner), kFree);
    std::fill(std::begin(xmm_owner), std::end(xmm_owner), kFree);
    for (int g = 0; g < 32; ++g) {
        if (gpr_pin[g] >= 0) {
            gpr_owner[gpr_pin[g]] = kPinned;
        }
        if (gpr_xmm_pin[g] >= 0 && gpr_xmm_pin[g] < 16) {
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
    mask_reg = -1;
    free_slots.clear();
    slots_used = 0;

    const Fusion f = ScanFusion(b);
    fused = f.fused;
    fuse_src = f.src;
    nan_checks.clear();
    quiet_compare.assign(n, false);
    const auto use = [&](u32 v, int pos) {
        if (v < base || v >= base + n) return;
        int& at = last[v - base];
        if (pos < at) return;
        // A value that a NaN check was to release now lives on
        if (const std::map<u32, NanCheck>::iterator check = nan_checks.find(static_cast<u32>(at - 1)); check != nan_checks.end()) std::erase(check->second.dying, v);
        at = pos;
    };
    test_only.assign(n, false);
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        if (i.opcode == O(Op::And32) || i.opcode == O(Op::And64)) {
            test_only[k] = i.args[0].kind == 1 && FitsImm32(i, 1, i.opcode == O(Op::And64));
        }
        if (i.opcode == O(Op::Identity) || i.opcode == O(Op::Void) || IsPseudo(i.opcode)) continue;
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1 && i.args[a].ref >= base && i.args[a].ref < base + n) test_only[i.args[a].ref - base] = false;
        }
    }
    if (b.term_value != ~0u) {
        const ArgRec& t = fn.insts[b.term_value].args[0];
        if (t.kind == 1 && t.ref >= base && t.ref < base + n) test_only[t.ref - base] = false;
    }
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
        if ((i.opcode == O(Op::VectorTableLookup128) || i.opcode == O(Op::VectorTableLookup64)) && i.args[1].kind == 1) {
            // VectorTable is a list of operands, materialized only at the lookup.
            for (const ArgRec& a : I(i.args[1].ref).args) {
                if (a.kind == 1) use(a.ref, static_cast<int>(k));
            }
        }
        if (f.fused[k]) {
            const InstRec& op = fn.insts[f.src[k]];
            if (SrcOf(op) == Src::Logic && !test_only[f.src[k] - base]) {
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
    const auto compared = [&](const InstRec& op, u32 at) {
        if (SrcOf(op) == Src::Logic && !test_only[at - base]) {
            use(at, static_cast<int>(n));
        } else {
            for (int a = 0; a < 2; ++a) {
                if (op.args[a].kind == 1) use(op.args[a].ref, static_cast<int>(n));
            }
        }
    };
    branch_steps = f.steps;
    fuse_term_op = f.term_op;
    if (f.term_fused) {
        compared(f.term_op, static_cast<u32>(f.term_src));
        for (const BranchStep& step : f.steps) compared(step.op, step.at);
        fuse_term_src = f.term_src;
    } else {
        fuse_term_src = -1;
    }
    // A condition reads the flags set in its block from their register, not from the state
    nzcv_src.assign(n + 1, -1);
    s32 flags = -1;
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        switch (static_cast<Op>(i.opcode)) {
        case Op::A64SetNZCV:
            flags = i.args[0].kind == 1 ? static_cast<s32>(i.args[0].ref) : -1;
            break;
        case Op::A64SetNZCVRaw: case Op::A64CallSupervisor: case Op::A64ExceptionRaised:
            flags = -1;
            break;
        case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV:
            if (flags >= 0 && !f.fused[k] && i.args[0].imm < 14) {
                nzcv_src[k] = flags;
                use(static_cast<u32>(flags), static_cast<int>(k));
            }
            break;
        default:
            break;
        }
    }
    if (flags >= 0 && b.kind == static_cast<u32>(BlockKind::Cond) && !f.term_fused && b.cond < 14) {
        nzcv_src[n] = flags;
        use(static_cast<u32>(flags), static_cast<int>(n));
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
    sink_arm0 = sink_arm1 = false;
    sink_jump_nzcv = false;
    sink_jump_op = -1;
    {
        bool live_internal = TermReadsFlags(b) || (b.kind == static_cast<u32>(BlockKind::Cond) && !f.term_fused && b.cond < 14);
        bool live = live_internal && nzcv_src[n] < 0;
        const bool can_sink_cond = b.kind == static_cast<u32>(BlockKind::Cond) && f.term_fused && b.cond < 14;
        const int t0 = (can_sink_cond || b.kind == static_cast<u32>(BlockKind::Jump)) ? block_of_pc_index[bi * 2 + 0] : -1;
        const int t1 = can_sink_cond ? block_of_pc_index[bi * 2 + 1] : -1;
        // The latch saves the flags that only its poll exposes (LoopPollEdge)
        const int loop = LoopPollEdge(bi);
        const bool l0 = t0 >= 0 && (flags_live_in[t0] || (back_edge[bi * 2] && loop != 0));
        const bool l1 = t1 >= 0 && (flags_live_in[t1] || (back_edge[bi * 2 + 1] && loop != 1));
        const bool can_sink_jump = b.kind == static_cast<u32>(BlockKind::Jump) && loop == 0 && !l0;
        const int ns = b.kind == static_cast<u32>(BlockKind::Jump) ? 1
                       : (b.kind == static_cast<u32>(BlockKind::Cond) || b.kind == static_cast<u32>(BlockKind::CheckBit)) ? 2
                                                                                                                         : 0;
        for (int s = 0; s < ns; ++s) {
            const int t = block_of_pc_index[bi * 2 + s];
            if (t >= 0 && (flags_live_in[t] || back_edge[bi * 2 + s])) {
                live = true;
            }
        }
        sink_arm0 = t0 >= 0 && flags_read_in[t0];
        sink_arm1 = t1 >= 0 && flags_read_in[t1];
        bool read = b.kind == static_cast<u32>(BlockKind::Cond) && !f.term_fused && b.cond < 14;
        for (int s = 0; s < ns; ++s) {
            const int t = block_of_pc_index[bi * 2 + s];
            read |= t >= 0 && flags_read_in[t];
        }
        for (u32 k = n; k-- > 0;) {
            const InstRec& i = fn.insts[base + k];
            switch (static_cast<Op>(i.opcode)) {
            case Op::A64SetNZCV: case Op::A64SetNZCVRaw:
                arm_flags[k] = read;
                read = false;
                break;
            case Op::A64GetNZCVRaw: case Op::A64GetCFlag:
                read = true;
                break;
            case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV:
                read |= !f.fused[k] && i.args[0].imm < 14;
                break;
            default:
                break;
            }
        }
        bool seen_set = false;
        for (u32 k = n; k-- > 0;) {
            const InstRec& i = fn.insts[base + k];
            switch (static_cast<Op>(i.opcode)) {
            case Op::A64SetNZCV:
                if (!seen_set && can_sink_cond && !live_internal && (l0 || l1 || loop >= 0) && i.args[0].kind == 1) {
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
                if (!seen_set && can_sink_jump && !live_internal && i.args[0].kind == 1) {
                    const InstRec& src_p = fn.insts[i.args[0].ref];
                    if (src_p.opcode == O(Op::GetNZCVFromOp) && src_p.args[0].kind == 1 &&
                        src_p.args[0].ref >= base && src_p.args[0].ref < base + k) {
                        const u32 op_ref = src_p.args[0].ref;
                        const InstRec& opi = fn.insts[op_ref];
                        const u16 opo = opi.opcode;
                        const bool op_ok = (opo == O(Op::Sub32) || opo == O(Op::Sub64) || opo == O(Op::Add32) ||
                                            opo == O(Op::Add64) || opo == O(Op::And32) || opo == O(Op::And64) ||
                                            opo == O(Op::Or32) || opo == O(Op::Or64) || opo == O(Op::Eor32) ||
                                            opo == O(Op::Eor64)) &&
                                           SrcOf(opi) != Src::None;
                        if (op_ok) {
                            bool tail_ok = true;
                            for (u32 j = op_ref - base + 1; j < n; ++j) {
                                const u16 jo = fn.insts[base + j].opcode;
                                const bool safe = (j == k) || jo == O(Op::Void) || jo == O(Op::Identity) ||
                                                  jo == O(Op::GetNZCVFromOp) || jo == O(Op::A64SetPC) ||
                                                  jo == O(Op::A64SetCheckBit) || jo == O(Op::PushRSB) ||
                                                  jo == O(Op::A64SetX) || jo == O(Op::A64SetW) || jo == O(Op::A64SetSP);
                                if (!safe) {
                                    tail_ok = false;
                                    break;
                                }
                            }
                            if (tail_ok) {
                                sink_jump_nzcv = true;
                                sink_jump_op = static_cast<s32>(op_ref);
                                live_after[k] = false;
                                live = false;
                                live_internal = false;
                                seen_set = true;
                                break;
                            }
                        }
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
                    live |= nzcv_src[k] < 0;
                    live_internal = true;
                }
                break;
            default:
                break;
            }
        }
    }
    PlanEdgeWrites(bi);
    // pseudo values needed (reverse)
    const auto read_flags = [&](s32 v) {
        if (v >= 0) needed[v - base] = arm_flags[v - base] = true;
    };
    read_flags(nzcv_src[n]);
    for (u32 k = n; k-- > 0;) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        if (o != O(Op::ConditionalSelectNZCV) || needed[k]) read_flags(nzcv_src[k]);
        if (o == O(Op::A64SetNZCV) && live_after[k] && i.args[0].kind == 1) {
            needed[i.args[0].ref - base] = true;
            if (arm_flags[k]) arm_flags[i.args[0].ref - base] = true;
        } else if (o == O(Op::ConditionalSelectNZCV) && needed[k]) {
            for (int a = 1; a < 3; ++a) {
                if (i.args[a].kind == 1) {
                    needed[i.args[a].ref - base] = true;
                    if (arm_flags[k]) arm_flags[i.args[a].ref - base] = true;
                }
            }
        } else if (o == O(Op::GetCFlagFromNZCV) && i.uses > 0 && i.args[0].kind == 1) {
            needed[i.args[0].ref - base] = true;
            arm_flags[i.args[0].ref - base] = true;
        } else if ((o == O(Op::GetCarryFromOp) || o == O(Op::GetOverflowFromOp)) && i.uses > 0) {
            needed[k] = true;
        }
    }
    for (std::vector<u32>& v : pseudo_of) {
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
    if (edge_flags_op >= 0) {
        for (const ArgRec& a : {edge_flags_inst.args[0], edge_flags_inst.args[1]}) {
            if (a.kind == 1) users[a.ref - base].push_back(static_cast<u32>(edge_flags_op));  // not folded into it
        }
    }
    const auto is_xmm_src_op = [&](u32 ref) -> bool {
        if (ref < base || ref >= base + n) return false;
        const InstRec& ri = fn.insts[ref];
        const u16 ro = ri.opcode;
        return IsFpScalar(ro) || ro == O(Op::FPDoubleToSingle) || ro == O(Op::FPSingleToDouble) ||
               ro == O(Op::FPNeg32) || ro == O(Op::FPNeg64) || ro == O(Op::FPAbs32) || ro == O(Op::FPAbs64) ||
               ro == O(Op::FPSqrt32) || ro == O(Op::FPSqrt64) || ro == O(Op::FPRoundInt32) || ro == O(Op::FPRoundInt64) ||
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
        bool producer = IsFpScalar(o) || o == O(Op::FPHalfToSingle) || o == O(Op::FPDoubleToSingle) || o == O(Op::FPSingleToDouble) || o == O(Op::FPFixedU32ToSingle) ||
                        o == O(Op::FPFixedS32ToSingle) || o == O(Op::FPFixedU32ToDouble) || o == O(Op::FPFixedS32ToDouble) ||
                        o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedS64ToSingle) || o == O(Op::FPFixedU64ToDouble) ||
                        o == O(Op::FPFixedS64ToDouble) || o == O(Op::FPNeg32) || o == O(Op::FPNeg64) ||
                        o == O(Op::FPAbs32) || o == O(Op::FPAbs64) || o == O(Op::FPSqrt32) || o == O(Op::FPSqrt64) ||
                        o == O(Op::FPRoundInt32) || o == O(Op::FPRoundInt64) ||
                        o == O(Op::FPMin32) || o == O(Op::FPMin64) || o == O(Op::FPMax32) || o == O(Op::FPMax64) ||
                        o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) || o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64) ||
                        o == O(Op::A64ReadMemory32) || o == O(Op::A64ReadMemory64) ||
                        (o == O(Op::A64GetX) && gpr_xmm_pin[GuestGprOf(i)] >= 0 && gpr_xmm_lane[GuestGprOf(i)] == 0) ||
                        o == O(Op::VectorGetElement32) || o == O(Op::VectorGetElement64);
        if ((o == O(Op::VectorGetElement32) || o == O(Op::VectorGetElement64)) && i.args[1].imm != 0) {
            // A single store writes the lane from the vector
            const u16 uo = users[k].size() == 1 ? fn.insts[users[k][0]].opcode : 0;
            if (uo == O(Op::A64WriteMemory32) || uo == O(Op::A64WriteMemory64)) producer = false;
        }
        if (o == O(Op::ConditionalSelect32) || o == O(Op::ConditionalSelect64)) {
            const bool s1_ref = i.args[1].kind == 1 && is_xmm_src_op(i.args[1].ref);
            const bool s2_ref = i.args[2].kind == 1 && is_xmm_src_op(i.args[2].ref);
            const bool s1_ok = s1_ref || i.args[1].kind == 2;
            const bool s2_ok = s2_ref || i.args[2].kind == 2;
            const bool constants = f.fused[k] && SrcOf(fn.insts[f.src[k]]) == Src::FpCmp;  // chosen by a mask
            producer = s1_ok && s2_ok && (s1_ref || s2_ref || constants);
        }
        if (o == O(Op::ZeroExtendWordToLong) && i.args[0].kind == 1) {
            const u32 a = i.args[0].ref;
            const u16 ao = fn.insts[a].opcode;
            producer = IsFpScalar(ao) || ao == O(Op::FPDoubleToSingle) || ao == O(Op::FPFixedU32ToSingle) || ao == O(Op::FPFixedS32ToSingle) ||
                       ao == O(Op::A64ReadMemory32) || ao == O(Op::VectorGetElement32);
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
                               uo == O(Op::FPSqrt32) || uo == O(Op::FPSqrt64) || uo == O(Op::FPRoundInt32) || uo == O(Op::FPRoundInt64) ||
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
    PlanNanChecks(users);

    // Address folding (Add64/Sub64 with imm32 -> [r14 + base + disp]), fused CheckBit
    // (TestBit / IsZero -> branch), and known zero-extended bit widths.
    addr_fold.assign(n, AddrFold{});
    lea_scale_fold.assign(n, LeaScaleFold{});
    addr_folded_only.assign(n, false);
    zext_bits.assign(n, 64);
    checkbit_fused = checkbit_diff = -1;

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
        case Op::ByteReverseHalf:
            zext_bits[k] = 16;
            break;
        case Op::A64GetW:
            if (gpr_pin[GuestGprOf(i)] < 0) {
                zext_bits[k] = 32;  // unpinned load uses 32-bit mov
            }
            break;
        case Op::And32:
        case Op::And64:
            if (i.args[1].kind == 2) {
                const u64 m = (o == O(Op::And32)) ? (i.args[1].imm & 0xFFFFFFFFull) : i.args[1].imm;
                if (m <= 0xFFull) zext_bits[k] = 8;
                else if (m <= 0xFFFFull) zext_bits[k] = 16;
                else if (m <= 0xFFFFFFFFull) zext_bits[k] = 32;
            } else if (o == O(Op::And32)) {
                zext_bits[k] = 32;
            }
            break;
        case Op::LogicalShiftRight32:
            if (i.args[1].kind == 2) {
                const u32 s = static_cast<u32>(i.args[1].imm & 0xFFu);
                if (s >= 24) zext_bits[k] = 8;
                else if (s >= 16) zext_bits[k] = 16;
                else zext_bits[k] = 32;
            } else {
                zext_bits[k] = 32;
            }
            break;
        case Op::LogicalShiftRight64:
            if (i.args[1].kind == 2) {
                const u32 s = static_cast<u32>(i.args[1].imm & 0xFFu);
                if (s >= 56) zext_bits[k] = 8;
                else if (s >= 48) zext_bits[k] = 16;
                else if (s >= 32) zext_bits[k] = 32;
            }
            break;
        case Op::A64ReadMemory32:
        case Op::ZeroExtendWordToLong:
        case Op::Add32: case Op::Sub32: case Op::Or32: case Op::Eor32: case Op::AndNot32: case Op::Not32:
        case Op::Mul32: case Op::LogicalShiftLeft32: case Op::ArithmeticShiftRight32:
        case Op::RotateRight32: case Op::RotateRightMasked32: case Op::LogicalShiftLeftMasked32:
        case Op::LogicalShiftRightMasked32: case Op::ArithmeticShiftRightMasked32:
        case Op::UnsignedDiv32: case Op::SignedDiv32: case Op::ReplicateBit32: case Op::ConditionalSelect32:
        case Op::ByteReverseWord: case Op::CountLeadingZeros32:
        case Op::CRC32ISO8: case Op::CRC32ISO16: case Op::CRC32ISO32: case Op::CRC32ISO64:
        case Op::CRC32Castagnoli8: case Op::CRC32Castagnoli16: case Op::CRC32Castagnoli32: case Op::CRC32Castagnoli64:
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
        if (BranchCompares(base + k)) {
            all_folded = false;
        }
        if (sink_jump_nzcv && sink_jump_op == static_cast<s32>(base + k)) {
            all_folded = false;
        }
        for (u32 u : users[k]) {
            const InstRec& ui = fn.insts[u];
            bool is_r = false, is_w = false;
            const int bytes = mem_bytes(ui.opcode, is_r, is_w);
            // Every access MemOperand folds reads the base there, even a store of the address itself
            const bool folded_here = (is_r || is_w) && ui.args[1].kind == 1 && ui.args[1].ref == base + k &&
                                     CanFoldMem(ui, addr_fold[k].disp, bytes, is_w);
            if (folded_here) {
                use(addr_fold[k].base_ref, static_cast<int>(u - base));
            }
            if (!folded_here || (is_w && ui.args[2].kind == 1 && ui.args[2].ref == base + k)) {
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
    def_pin.assign(n, -1);
    def_xpin.assign(n, -1);
    direct_pin_q.assign(n, -1);
    mem64_to_xmm_gpr.assign(n, -1);
    ldp_pair.assign(n, LdpPair{});
    stp_pair.assign(n, StpPair{});
    ldp_mem_pair.assign(n, MemGprPair{});
    stp_mem_pair.assign(n, MemGprPair{});
    // Whether value `ref` can be read as late as `k`: it may be left in the guest register it was read from or written
    // to, which must not change before. A result that is known before `k` may be computed in its register early.
    const auto readable_at = [&](u32 ref, u32 k) {
        const auto kept = [&](u32 at) {
            const int q = GuestQOf(fn.insts[at]), g = GuestGprOf(fn.insts[at]);
            if (q < 0 && g < 0) return true;
            for (u32 j = at + 1; j < base + n; ++j) {
                const InstRec& w = fn.insts[j];
                if (!IsGuestWrite(w) || GuestQOf(w) != q || GuestGprOf(w) != g) continue;
                const ArgRec& v = WrittenValue(w);
                if (j < base + k || (v.kind == 1 && v.ref < base + k)) return false;
            }
            return true;
        };
        if (last[ref - base] >= static_cast<int>(k)) return true;
        if (!kept(ref)) return false;
        return std::all_of(users[ref - base].begin(), users[ref - base].end(),
                           [&](u32 u) { return u >= base + k || !IsGuestWrite(fn.insts[u]) || kept(u); });
    };
    skip_inst.assign(n, false);
    sunk_add_at_set.assign(n, -1);
    realias_set.assign(n, false);
    fp_mem_fold.assign(n, FpMemFold{});
    checkbit_mem_gpr = -1;
    checkbit_mem_wide = false;
    checkbit_src_ref = ~0u;
    cmp_mem_arg0.assign(n, -1);
    cmp_mem_arg1.assign(n, -1);
    rmw_mem_gpr.assign(n, -1);
    alu_mem_rhs.assign(n, -1);
    if (checkbit_fused >= 0) {
        const InstRec& ci = fn.insts[static_cast<u32>(checkbit_fused)];
        const u16 co = ci.opcode;
        if (co != O(Op::TestBit) && ci.args[0].kind == 1 && ci.args[0].ref >= base && ci.args[0].ref < base + n) {
            const u32 k = ci.args[0].ref - base;
            const InstRec& di = fn.insts[base + k];
            const bool same = di.opcode == (co == O(Op::IsZero64) ? O(Op::Sub64) : O(Op::Sub32));
            bool ok = same && users[k].size() == 1 && di.args[0].kind == 1 && di.args[2].kind == 2 && di.args[2].imm == 1;
            for (u32 j = k + 1; ok && j < n; ++j) ok = !IsGuestWrite(fn.insts[base + j]);
            if (ok) {
                checkbit_diff = static_cast<s32>(base + k);
                skip_inst[k] = true;
                for (int a = 0; a < 2; ++a) {
                    if (di.args[a].kind == 1) use(di.args[a].ref, static_cast<int>(n));
                }
            }
        }
        if (ci.args[0].kind == 1 && checkbit_diff < 0) {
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
    if (b.kind == static_cast<u32>(BlockKind::Cond) && f.term_fused && f.steps.empty() && b.cond < 14 && f.term_src >= static_cast<s32>(base)) {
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
                bool a0_only_up_to_tk = !EdgeReads(a0);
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
                const InstRec& set_inst = fn.insts[u_set];
                const int gg = GuestGprOf(gi);
                const bool get_ok = is_w ? (gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP))
                                         : (gi.opcode == O(Op::A64GetW) || gi.opcode == O(Op::A64GetX));
                const bool set_ok = is_w ? (set_inst.opcode == O(Op::A64SetX) || set_inst.opcode == O(Op::A64SetSP))
                                         : (set_inst.opcode == O(Op::A64SetW));
                if (a0_only_up_to_tk && gg >= 0 && gpr_pin[gg] >= 0 && get_ok && set_ok && GuestGprOf(set_inst) == gg) {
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

    // Skip FPCompare32/64 when its packed NZCV result is only consumed by dead A64SetNZCV
    // (fused consumers re-emit vucomiss/d directly).
    for (u32 k = 0; k < n; ++k) {
        const u16 o = fn.insts[base + k].opcode;
        if ((o != O(Op::FPCompare32) && o != O(Op::FPCompare64)) || needed[k]) continue;
        if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 &&
            fn.insts[b.term_value].args[0].ref == base + k) {
            continue;
        }
        bool all_dead_set = true;
        for (u32 u : users[k]) {
            const u16 user = fn.insts[u].opcode;
            if ((user != O(Op::A64SetNZCV) || live_after[u - base]) && (user != O(Op::ConditionalSelectNZCV) || needed[u - base])) {
                all_dead_set = false;
                break;
            }
        }
        if (all_dead_set) {
            skip_inst[k] = true;
        }
    }
    // The operands that a conditional comparison selects, when the branch compares what they are selected from
    for (u32 k = n; !f.steps.empty() && k-- > 0;) {
        const u16 o = fn.insts[base + k].opcode;
        if (o != O(Op::ConditionalSelect32) && o != O(Op::ConditionalSelect64)) continue;
        const auto compares = [&](u32 g) {
            const InstRec& i = fn.insts[g];
            return SrcOf(i) == Src::FpCmp && (i.args[0].ref == base + k || i.args[1].ref == base + k);
        };
        bool read = users[k].empty();
        for (u32 u : users[k]) read |= !skip_inst[u - base] || !compares(u);
        for (u32 j = 0; j < n; ++j) read |= f.fused[j] && !skip_inst[j] && compares(static_cast<u32>(f.src[j]));
        if (!read) skip_inst[k] = true;
    }

    // Scaled-index LEA fusion: Add(base, Lsl(idx, 1|2|3)) (+ optional imm32 disp) -> `lea d, [base + idx*scale + disp]`
    {
        const auto is_term_or_fused = [&](u32 gidx) -> bool {
            if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 &&
                fn.insts[b.term_value].args[0].ref == gidx) {
                return true;
            }
            if (BranchCompares(gidx)) return true;
            if (sink_jump_nzcv && sink_jump_op == static_cast<s32>(gidx)) return true;
            for (u32 j = 0; j < n; ++j) {
                if (f.fused[j] && f.src[j] == static_cast<s32>(gidx)) return true;
            }
            return false;
        };
        for (u32 k = 0; k < n; ++k) {
            if (skip_inst[k] || addr_folded_only[k] || inplace_pin[k] >= 0 || !pseudo_of[k].empty() ||
                is_term_or_fused(base + k)) continue;
            const InstRec& i = fn.insts[base + k];
            const u16 o = i.opcode;
            const bool is_add = (o == O(Op::Add64) || o == O(Op::Add32));
            const bool is_sub = (o == O(Op::Sub64) || o == O(Op::Sub32));
            if (!is_add && !is_sub) continue;
            const bool is_w = (i.type & kU64) != 0;
            const bool neutral = i.args[2].kind == 2 && (is_sub ? (i.args[2].imm == 1) : (i.args[2].imm == 0));
            if (!neutral) continue;
            if (is_add && i.args[0].kind == 1 && i.args[1].kind == 1) {
                const u16 want_lsl = is_w ? O(Op::LogicalShiftLeft64) : O(Op::LogicalShiftLeft32);
                for (int side = 1; side >= 0; --side) {
                    const u32 sref = i.args[side].ref;
                    const u32 bref = i.args[1 - side].ref;
                    if (sref == bref || sref < base || sref >= base + k || bref < base || bref >= base + k) continue;
                    const u32 sk = sref - base;
                    if (skip_inst[sk] || skip_inst[bref - base] || !pseudo_of[sk].empty()) continue;
                    const InstRec& shift_inst = fn.insts[sref];
                    if (shift_inst.opcode != want_lsl || shift_inst.args[0].kind != 1 || shift_inst.args[1].kind != 2) continue;
                    const u32 sh = static_cast<u32>(shift_inst.args[1].imm & 0xFFu);
                    if (sh < 1 || sh > 3) continue;
                    const u32 iref = shift_inst.args[0].ref;
                    if (iref < base || iref >= base + k || skip_inst[iref - base]) continue;
                    if (users[sk].size() == 1 && !is_term_or_fused(sref)) {
                        skip_inst[sk] = true;
                        lea_scale_fold[k] = LeaScaleFold{bref, iref, static_cast<u8>(1u << sh), 0};
                        use(bref, static_cast<int>(k));
                        use(iref, static_cast<int>(k));
                        break;
                    }
                }
            } else if (i.args[0].kind == 1 && FitsImm32(i, 1, is_w) && (!is_sub || static_cast<s64>(Imm(i, 1)) != INT64_MIN)) {
                const u32 pref = i.args[0].ref;
                if (pref >= base && pref < base + k) {
                    const u32 pk = pref - base;
                    const LeaScaleFold& pf = lea_scale_fold[pk];
                    if (pf.scale != 0 && pf.disp == 0 && !skip_inst[pk] &&
                        ((fn.insts[pref].type & kU64) != 0) == is_w &&
                        users[pk].size() == 1 && !is_term_or_fused(pref)) {
                        const s32 disp = is_sub ? -static_cast<s32>(static_cast<u32>(Imm(i, 1)))
                                                : static_cast<s32>(static_cast<u32>(Imm(i, 1)));
                        skip_inst[pk] = true;
                        addr_fold[k] = AddrFold{};  // its base is gone: accesses use the result itself
                        lea_scale_fold[k] = LeaScaleFold{pf.base_ref, pf.idx_ref, pf.scale, disp};
                        use(pf.base_ref, static_cast<int>(k));
                        use(pf.idx_ref, static_cast<int>(k));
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
            const bool ok_u = IsFpScalar(uo) || uo == O(Op::FPCompare32) || uo == O(Op::FPCompare64) ||
                              uo == O(Op::FPDoubleToSingle) || uo == O(Op::FPSingleToDouble) ||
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
            } else if (o == O(Op::A64GetX) && gpr_xmm_pin[g] >= 0 && gpr_xmm_pin[g] < 16) {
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
    fp_swap.assign(n, false);
    is_zero_vec.assign(n, false);
    vec_elem_fold.assign(n, VecElemFold{});
    skip_vec_op.assign(n, false);
    get_q_clean.assign(n, 0);
    store_lane_fold.assign(n, StoreLaneFold{});
    u32 cur_qz32 = bi < q_zext32_in.size() ? q_zext32_in[bi] : 0u;
    u32 cur_qz64 = bi < q_zext64_in.size() ? q_zext64_in[bi] : 0u;
    const auto arg_zext_ok = [&](const InstRec& inst, int a, int wbits) -> bool {
        if (inst.args[a].kind == 2) {
            return wbits >= 64 || inst.args[a].imm <= 0xFFFFFFFFull;
        }
        if (inst.args[a].kind != 1) return false;
        const u32 ref = inst.args[a].ref;
        if (ref < base || ref >= base + n) return false;
        const u32 rk = ref - base;
        if (xmm_zext_bits[rk] <= wbits) return true;
        if (wbits >= 64 && !xmm_class[rk] && !(fn.insts[ref].type & kU128)) return true;  // ValXmm loads GPR via vmovq -> upper 64 bits zero
        return false;
    };
    // x86 takes the upper bits of the result from the first operand: one that has zeros there. A constant is
    // second, read from memory. The check for NaNs makes up for the order of two NaN operands: without it
    // only a number may trade places.
    const auto swaps = [&](u32 k, int wbits) {
        const InstRec& i = fn.insts[base + k];
        const Op o = static_cast<Op>(i.opcode);
        if (opts.fast_nan || (o != Op::FPAdd32 && o != Op::FPAdd64 && o != Op::FPMul32 && o != Op::FPMul64) || i.args[1].kind != 1) return false;
        if (i.args[0].kind == 2) return !opts.FloatTraps() || !IsNanConstant(i.args[0].imm, o == Op::FPAdd64 || o == Op::FPMul64);
        return !opts.FloatTraps() && !arg_zext_ok(i, 0, wbits) && arg_zext_ok(i, 1, wbits);
    };
    for (u32 k = 0; k < n; ++k) {
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        switch (static_cast<Op>(o)) {
        case Op::A64ReadMemory32:
            if (xmm_class[k]) xmm_zext_bits[k] = 32;
            break;
        case Op::A64GetS: {
            const int gq = static_cast<int>(i.args[0].imm);
            const bool clean32 = gq >= 0 && gq < 32 && ((cur_qz32 >> gq) & 1u) != 0;
            const bool clean64 = gq >= 0 && gq < 32 && ((cur_qz64 >> gq) & 1u) != 0;
            if (clean32) get_q_clean[k] = 1;
            if (!alias_ok[k] || clean32) xmm_zext_bits[k] = 32;
            else if (clean64) xmm_zext_bits[k] = 64;
            break;
        }
        case Op::A64GetQ: {
            const int gq = static_cast<int>(i.args[0].imm);
            if (gq >= 0 && gq < 32) {
                if ((cur_qz32 >> gq) & 1u) xmm_zext_bits[k] = 32;
                else if ((cur_qz64 >> gq) & 1u) xmm_zext_bits[k] = 64;
            }
            break;
        }
        case Op::A64SetS: {
            const int gq = static_cast<int>(i.args[0].imm);
            if (gq >= 0 && gq < 32) {
                cur_qz32 |= (1u << gq);
                cur_qz64 |= (1u << gq);
            }
            break;
        }
        case Op::A64SetD: {
            const int gq = static_cast<int>(i.args[0].imm);
            if (gq >= 0 && gq < 32) {
                cur_qz32 &= ~(1u << gq);
                cur_qz64 |= (1u << gq);
            }
            break;
        }
        case Op::A64CallSupervisor:
        case Op::A64ExceptionRaised:
            cur_qz32 = 0u;
            cur_qz64 = 0u;
            break;
        case Op::FPFixedU32ToSingle:
        case Op::FPFixedS32ToSingle:
        case Op::FPFixedU64ToSingle:
        case Op::FPFixedS64ToSingle:
        case Op::FPAbs32:
        case Op::FPRecipEstimate32:
        case Op::FPRSqrtEstimate32:
            if (xmm_class[k]) xmm_zext_bits[k] = 32;
            break;
        case Op::FPFixedU32ToDouble:
        case Op::FPFixedS32ToDouble:
        case Op::FPFixedU64ToDouble:
        case Op::FPFixedS64ToDouble:
        case Op::FPAbs64:
        case Op::FPRSqrtEstimate64:
            if (xmm_class[k]) xmm_zext_bits[k] = 64;
            break;
        case Op::ZeroExtendWordToLong:
            if (xmm_class[k]) xmm_zext_bits[k] = 32;
            break;
        case Op::VectorGetElement32:
        case Op::VectorGetElement64:
            if (!xmm_class[k]) break;
            if (i.args[1].imm != 0) {
                xmm_zext_bits[k] = o == O(Op::VectorGetElement32) ? 32 : 64;
            } else if (i.args[0].kind == 1 && i.args[0].ref >= base) {
                xmm_zext_bits[k] = xmm_zext_bits[i.args[0].ref - base];  // the register itself
            }
            break;
        case Op::A64ReadMemory64:
            if (xmm_class[k]) xmm_zext_bits[k] = 64;
            if (skip_inst[k]) break;
            // Direct solo load into an unpaired XMM-backed GPR pin
            for (u32 u : users[k]) {
                const InstRec& ui = fn.insts[u];
                if (ui.opcode != O(Op::A64SetX) || skip_set[u - base]) continue;
                const int gg = GuestGprOf(ui);
                if (gg < 0 || gpr_xmm_pin[gg] < 0 || gpr_xmm_pin[gg] >= 16 || gpr_xmm_partner[gg] >= 0) continue;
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
        case Op::A64GetD: {
            const int gq = static_cast<int>(i.args[0].imm);
            const bool clean32 = gq >= 0 && gq < 32 && ((cur_qz32 >> gq) & 1u) != 0;
            const bool clean64 = gq >= 0 && gq < 32 && ((cur_qz64 >> gq) & 1u) != 0;
            if (clean64) get_q_clean[k] = 1;
            if (alias_ok[k] && clean32) xmm_zext_bits[k] = 32;
            else if (!alias_ok[k] || clean64) xmm_zext_bits[k] = 64;
            break;
        }
        case Op::FPAdd32: case Op::FPSub32: case Op::FPMul32: case Op::FPDiv32:
            fp_swap[k] = swaps(k, 32);
            if (xmm_class[k] && fp_swap[k]) {
                xmm_zext_bits[k] = arg_zext_ok(i, 1, 32) ? 32 : 128;
            } else if (xmm_class[k] && arg_zext_ok(i, 0, 32) && (!opts.fast_nan || arg_zext_ok(i, 1, 32))) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPMulAdd32: case Op::FPMulSub32:
            if (xmm_class[k] && arg_zext_ok(i, 0, 32) &&
                (!opts.fast_nan || (arg_zext_ok(i, 1, 32) && arg_zext_ok(i, 2, 32)))) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPAdd64: case Op::FPSub64: case Op::FPMul64: case Op::FPDiv64:
            fp_swap[k] = swaps(k, 64);
            if (xmm_class[k] && fp_swap[k]) {
                xmm_zext_bits[k] = arg_zext_ok(i, 1, 64) ? 64 : 128;
            } else if (xmm_class[k] && arg_zext_ok(i, 0, 64) && (!opts.fast_nan || arg_zext_ok(i, 1, 64))) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::FPMulAdd64: case Op::FPMulSub64:
            if (xmm_class[k] && arg_zext_ok(i, 0, 64) &&
                (!opts.fast_nan || (arg_zext_ok(i, 1, 64) && arg_zext_ok(i, 2, 64)))) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::FPNeg32: case Op::FPSqrt32:
            if (xmm_class[k] && arg_zext_ok(i, 0, 32)) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPNeg64: case Op::FPSqrt64:
            if (xmm_class[k] && arg_zext_ok(i, 0, 64)) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::FPRoundInt32:
            if (xmm_class[k] && (i.args[1].imm > 4 || arg_zext_ok(i, 0, 32))) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPRoundInt64:
            if (xmm_class[k] && (i.args[1].imm > 4 || arg_zext_ok(i, 0, 64))) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::FPDoubleToSingle:
            if (xmm_class[k] && ((i.nargs > 1 && i.args[1].imm != 0) || arg_zext_ok(i, 0, 32))) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPSingleToDouble:
            if (xmm_class[k] && arg_zext_ok(i, 0, 64)) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::FPMin32: case Op::FPMax32: case Op::FPMinNumeric32: case Op::FPMaxNumeric32:
            if (xmm_class[k] && arg_zext_ok(i, 0, 32) && arg_zext_ok(i, 1, 32)) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPMin64: case Op::FPMax64: case Op::FPMinNumeric64: case Op::FPMaxNumeric64:
            if (xmm_class[k] && arg_zext_ok(i, 0, 64) && arg_zext_ok(i, 1, 64)) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::ZeroExtendLongToQuad:
            xmm_zext_bits[k] = 64;
            if (i.args[0].kind == 1 && i.args[0].ref >= base && i.args[0].ref < base + n) {
                const u32 r0 = i.args[0].ref - base;
                const InstRec& ri0 = fn.insts[base + r0];
                const int g0 = GuestGprOf(ri0);
                const bool gpr_src = !xmm_class[r0] && !(ri0.type & kU128) && !(g0 >= 0 && gpr_xmm_pin[g0] >= 0);
                if (xmm_zext_bits[r0] <= 64) {
                    skip_xmm_zext[k] = true;
                    xmm_zext_bits[k] = xmm_zext_bits[r0];
                } else if (gpr_src) {
                    skip_xmm_zext[k] = true;
                } else if (scalar_only_users(k, true)) {
                    skip_xmm_zext[k] = true;
                    xmm_zext_bits[k] = 128;  // nobody reads it
                }
            }
            break;
        case Op::VectorReduceAdd32:
            xmm_zext_bits[k] = 32;
            break;
        case Op::VectorBroadcastLower8:
        case Op::VectorBroadcastLower16:
        case Op::VectorBroadcastLower32:
        case Op::VectorBroadcastElementLower8:
        case Op::VectorBroadcastElementLower16:
        case Op::VectorBroadcastElementLower32:
        case Op::VectorExtractLower:
        case Op::FPVectorPairedAddLower32:
        case Op::VectorPairedAddLower8:
        case Op::VectorPairedAddLower16:
        case Op::VectorPairedAddLower32:
        case Op::VectorDeinterleaveEvenLower16:
        case Op::VectorDeinterleaveOddLower16:
        case Op::VectorNarrow16:
        case Op::VectorNarrow32:
        case Op::VectorNarrow64:
        case Op::FPRecipStepFused32:
        case Op::FPRecipStepFused64:
        case Op::FPRSqrtStepFused32:
        case Op::FPRSqrtStepFused64:
            xmm_zext_bits[k] = 64;
            break;
        case Op::ConditionalSelect32:
            if (xmm_class[k] && arg_zext_ok(i, 1, 32) && arg_zext_ok(i, 2, 32)) {
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::ConditionalSelect64:
            if (xmm_class[k] && arg_zext_ok(i, 1, 64) && arg_zext_ok(i, 2, 64)) {
                xmm_zext_bits[k] = 64;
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
                                      (uo == O(Op::VectorGetElement64) && ui.args[1].imm == 0) ||
                                      (uo == O(Op::VectorBroadcastElementLower32) && ui.args[1].imm <= 1) ||
                                      (uo == O(Op::VectorSetElement64) && ui.args[1].imm == 1) ||
                                      uo == O(Op::VectorInterleaveLower32) || uo == O(Op::VectorInterleaveLower64) ||
                                      uo == O(Op::VectorExtractLower) || uo == O(Op::FPVectorPairedAddLower32);
                    // not VectorZeroUpper: that user may be skipped in turn, trusting this one
                    if (!ok_u) {
                        low64_only = false;
                        break;
                    }
                }
                if (xmm_zext_bits[r0] <= 64 || low64_only) {
                    skip_xmm_zext[k] = true;
                    xmm_zext_bits[k] = xmm_zext_bits[r0];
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
        case Op::FPVectorAdd32: case Op::FPVectorAdd64:
        case Op::FPVectorSub32: case Op::FPVectorSub64:
        case Op::FPVectorMul32: case Op::FPVectorMul64:
        case Op::FPVectorGreater32: case Op::FPVectorGreater64:
        case Op::VectorAdd8: case Op::VectorAdd16: case Op::VectorAdd32: case Op::VectorAdd64:
        case Op::VectorSub8: case Op::VectorSub16: case Op::VectorSub32: case Op::VectorSub64:
        case Op::VectorMultiply16: case Op::VectorMultiply32:
        case Op::VectorOr:
        case Op::VectorAnd:
        case Op::VectorEor:
        case Op::VectorAndNot:
            if (arg_zext_ok(i, 0, 64) && arg_zext_ok(i, 1, 64)) {
                xmm_zext_bits[k] = 64;
            }
            if ((o == O(Op::VectorOr) || o == O(Op::VectorAnd)) && i.args[0].kind == 1 && i.args[1].kind == 1 &&
                i.args[0].ref == i.args[1].ref && IsZeroVec(i.args[0].ref)) {
                is_zero_vec[k] = true;
                xmm_zext_bits[k] = 32;
            }
            break;
        case Op::FPVectorAbs32: case Op::FPVectorAbs64:
        case Op::VectorLogicalShiftLeft16: case Op::VectorLogicalShiftLeft32: case Op::VectorLogicalShiftLeft64:
        case Op::VectorArithmeticShiftRight16: case Op::VectorArithmeticShiftRight32:
        case Op::VectorLogicalShiftRight16: case Op::VectorLogicalShiftRight32: case Op::VectorLogicalShiftRight64:
            if (arg_zext_ok(i, 0, 64)) {
                xmm_zext_bits[k] = 64;
            }
            break;
        case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64: {
            if (inplace_pin[k] >= 0) break;  // already claimed by term_flags_live
            const bool is_sub = o == O(Op::Sub32) || o == O(Op::Sub64);
            const bool is_w = (i.type & kU64) != 0;
            const bool neutral = i.args[2].kind == 2 && ((is_sub && i.args[2].imm == 1) || (!is_sub && i.args[2].imm == 0));
            if (pseudo_of[k].empty() && !(sink_jump_nzcv && static_cast<s32>(base + k) == sink_jump_op) &&
                neutral && !addr_folded_only[k] && i.args[0].kind == 1 &&
                !users[k].empty() && !BranchCompares(base + k)) {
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
                        const InstRec& set_inst = fn.insts[base + k + 1];
                        const bool set_ok = is_w ? (set_inst.opcode == O(Op::A64SetX) || set_inst.opcode == O(Op::A64SetSP))
                                                 : (set_inst.opcode == O(Op::A64SetW));
                        const int va = set_inst.opcode == O(Op::A64SetSP) ? 0 : 1;
                        const int sgg = (set_ok && set_inst.args[va].kind == 1 && set_inst.args[va].ref == base + k) ? GuestGprOf(set_inst) : -1;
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
                                if (lea_scale_fold[k].scale == 0 && last[a0 - base] == static_cast<int>(k) && get_ok && GuestGprOf(gi) == sgg) {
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
                    if (lea_scale_fold[k].scale == 0 && users[k].size() == 1 && users[k][0] > base + k + 1 &&
                        !(sink_jump_nzcv && static_cast<s32>(users[k][0]) > sink_jump_op)) {
                        const u32 u = users[k][0];
                        const InstRec& set_inst = fn.insts[u];
                        const bool set_ok = is_w ? (set_inst.opcode == O(Op::A64SetX) || set_inst.opcode == O(Op::A64SetSP))
                                                 : (set_inst.opcode == O(Op::A64SetW));
                        const int sgg = set_ok ? GuestGprOf(set_inst) : -1;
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
            const bool is_word = o == O(Op::A64SetW);
            if (gg >= 0 && (gpr_pin[gg] >= 0 || gpr_xmm_pin[gg] >= 0) && i.args[va].kind == 1) {
                const u32 vref = i.args[va].ref;
                if (vref >= base && vref < base + n && last[vref - base] > static_cast<int>(k) &&
                    (!is_word || zext_bits[vref - base] <= 32)) {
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
            if (q >= 0 && q < 32) {
                const int sbits = (i.args[1].kind == 1 && i.args[1].ref >= base && i.args[1].ref < base + k)
                                      ? xmm_zext_bits[i.args[1].ref - base] : 128;
                if (sbits <= 32) { cur_qz32 |= (1u << q); cur_qz64 |= (1u << q); }
                else if (sbits <= 64) { cur_qz32 &= ~(1u << q); cur_qz64 |= (1u << q); }
                else { cur_qz32 &= ~(1u << q); cur_qz64 &= ~(1u << q); }
            }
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
                            if (sv >= base && sv < base + n && readable_at(sv, k)) {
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
                        if (sv >= base && sv < base + n && readable_at(sv, k)) {
                            skip_vec_op[vref - base] = true;
                            skip_vec_op[gref - base] = true;
                            vec_elem_fold[k] = VecElemFold{sv, static_cast<u8>(fn.insts[vref].args[1].imm)};
                            use(sv, static_cast<int>(k));
                            break;
                        }
                    }
                    if (vref >= base && vref < base + n && readable_at(vref, k)) {
                        skip_vec_op[gref - base] = true;
                        vec_elem_fold[k] = VecElemFold{vref, slane};
                        use(vref, static_cast<int>(k));
                    }
                }
            }
            break;
        }
        default:
            if (IsLowerVectorOp(o)) xmm_zext_bits[k] = 64;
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

    // Fold 64-bit RMW (GetX -> Add/Sub/And/Or/Eor imm32 -> SetX) and single-use unpinned GetX/W RHS
    // directly into [r15 + GprOffset(gg)] memory operands.
    {
        const auto is_fused_src = [&](u32 gidx) -> bool {
            if (BranchCompares(gidx)) return true;
            if (sink_jump_nzcv && sink_jump_op == static_cast<s32>(gidx)) return true;
            for (u32 j = 0; j < n; ++j) {
                if (f.fused[j] && f.src[j] == static_cast<s32>(gidx)) return true;
            }
            return false;
        };
        const auto is_term_arg = [&](u32 gidx) -> bool {
            return b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 &&
                   fn.insts[b.term_value].args[0].ref == gidx;
        };
        for (u32 k = 0; k < n; ++k) {
            if (skip_inst[k] || addr_folded_only[k] || inplace_pin[k] >= 0 || lea_pin[k] >= 0 ||
                lea_scale_fold[k].scale != 0 || cmp_mem_arg0[k] >= 0 || cmp_mem_arg1[k] >= 0) {
                continue;
            }
            const InstRec& op = fn.insts[base + k];
            const u16 o = op.opcode;
            const bool is_add = o == O(Op::Add32) || o == O(Op::Add64);
            const bool is_sub = o == O(Op::Sub32) || o == O(Op::Sub64);
            const bool is_bit = o == O(Op::And32) || o == O(Op::And64) || o == O(Op::Or32) || o == O(Op::Or64) ||
                                o == O(Op::Eor32) || o == O(Op::Eor64);
            if (!is_add && !is_sub && !is_bit) continue;
            const bool is_w = (op.type & kU64) != 0;
            const bool neutral = is_bit || (op.args[2].kind == 2 && (is_sub ? op.args[2].imm == 1 : op.args[2].imm == 0));

            // 1) 64-bit RMW on unpinned guest GPR: `add/sub/and/or/xor qword[r15+off], imm32`
            if (is_w && neutral && pseudo_of[k].empty() && FitsImm32(op, 1, true) && op.args[0].kind == 1 &&
                users[k].size() == 1 && !is_term_arg(base + k) && !is_fused_src(base + k)) {
                const u32 gref = op.args[0].ref;
                const u32 u = users[k][0];
                if (gref >= base && gref < base + k && !skip_inst[gref - base] && users[gref - base].size() == 1 &&
                    !is_term_arg(gref) && u > base + k && u < base + n && !skip_set[u - base]) {
                    const InstRec& gi = fn.insts[gref];
                    const InstRec& set_inst = fn.insts[u];
                    const bool get_ok = gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP);
                    const bool set_ok = set_inst.opcode == O(Op::A64SetX) || set_inst.opcode == O(Op::A64SetSP);
                    const int va = set_inst.opcode == O(Op::A64SetSP) ? 0 : 1;
                    const int gg = (get_ok && set_ok && set_inst.args[va].kind == 1 && set_inst.args[va].ref == base + k)
                                       ? GuestGprOf(gi)
                                       : -1;
                    if (gg >= 0 && gg == GuestGprOf(set_inst) && gpr_pin[gg] < 0 && gpr_xmm_pin[gg] < 0) {
                        bool ok = true;
                        for (u32 j = gref - base + 1; j < u - base; ++j) {
                            if (j == k) continue;
                            if (GuestGprOf(fn.insts[base + j]) == gg) {
                                ok = false;
                                break;
                            }
                        }
                        if (ok) {
                            skip_inst[gref - base] = true;
                            skip_set[u - base] = true;
                            rmw_mem_gpr[k] = static_cast<s8>(gg);
                            continue;
                        }
                    }
                }
            }

            // 2) RHS memory operand fold: `add/sub/and/or/xor d, [r15+off]`
            if (last[k] != static_cast<int>(k) && op.args[1].kind == 1 && !is_fused_src(base + k)) {
                const u32 gref = op.args[1].ref;
                if (gref >= base && gref < base + k && !skip_inst[gref - base] && users[gref - base].size() == 1 &&
                    !is_term_arg(gref) && !(op.args[0].kind == 1 && op.args[0].ref == gref) &&
                    !(is_add && !neutral && op.args[2].kind == 1 && op.args[2].ref == gref) &&
                    !(is_sub && !neutral && op.args[2].kind == 1 && op.args[2].ref == gref)) {
                    const InstRec& gi = fn.insts[gref];
                    const bool ok_get = is_w ? (gi.opcode == O(Op::A64GetX) || gi.opcode == O(Op::A64GetSP))
                                             : (gi.opcode == O(Op::A64GetW) || gi.opcode == O(Op::A64GetX));
                    const int gg = ok_get ? GuestGprOf(gi) : -1;
                    if (gg >= 0 && gpr_pin[gg] < 0 && gpr_xmm_pin[gg] < 0) {
                        bool clobbered = false;
                        for (u32 j = gref - base + 1; j < k; ++j) {
                            const InstRec& mid = fn.insts[base + j];
                            if (IsGuestWrite(mid) && GuestGprOf(mid) == gg) {
                                clobbered = true;
                                break;
                            }
                        }
                        if (!clobbered) {
                            skip_inst[gref - base] = true;
                            alu_mem_rhs[k] = static_cast<s8>(gg);
                        }
                    }
                }
            }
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
            for (PageStat& ps : pages) {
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

    // No memory access moves across these: another thread relies on their order
    const auto orders_memory = [](const InstRec& i) {
        const auto ordered = [](const ArgRec& acc) {
            return acc.kind != 2 || acc.imm >= static_cast<u64>(Dynarmic::IR::AccType::ORDERED);
        };
        switch (static_cast<Op>(i.opcode)) {
        case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64:
        case Op::A64ReadMemory128:
            return ordered(i.args[2]);
        case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32: case Op::A64WriteMemory64:
        case Op::A64WriteMemory128:
            return ordered(i.args[3]);
        case Op::A64ExclusiveReadMemory8: case Op::A64ExclusiveReadMemory16: case Op::A64ExclusiveReadMemory32:
        case Op::A64ExclusiveReadMemory64: case Op::A64ExclusiveReadMemory128: case Op::A64ExclusiveWriteMemory8:
        case Op::A64ExclusiveWriteMemory16: case Op::A64ExclusiveWriteMemory32: case Op::A64ExclusiveWriteMemory64:
        case Op::A64ExclusiveWriteMemory128:
        case Op::A64CallSupervisor: case Op::A64ExceptionRaised: case Op::A64DataMemoryBarrier:
        case Op::A64DataSynchronizationBarrier: case Op::A64DataCacheOperationRaised:
            return true;
        default:
            return false;
        }
    };

    // Fast-NaN: fold single-use A64ReadMemory32/64/128 directly into scalar/vector FP & FMA instructions
    if (opts.fast_nan && !opts.fastmem_traps) {
        const auto is_mem_barrier_or_write = [&](const InstRec& i) {
            switch (static_cast<Op>(i.opcode)) {
            case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32:
            case Op::A64WriteMemory64: case Op::A64WriteMemory128:
                return true;
            default:
                return orders_memory(i);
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
                    if (is_mem_barrier_or_write(fn.insts[base + j])) {
                        blocked = true;
                        break;
                    }
                }
                if (blocked) continue;
                // Extend address base liveness to k
                if (li.args[1].kind == 1 && li.args[1].ref >= base && li.args[1].ref < base + n) {
                    const u32 aref = li.args[1].ref;
                    const u32 bref = addr_fold[aref - base].base_ref != ~0u ? addr_fold[aref - base].base_ref : aref;
                    if (!readable_at(bref, k)) continue;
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
        for (u32 first_idx = 0; first_idx < n; ++first_idx) {
            // A solo XMM load already owns a skipped SetX. Pairing either half
            // would bypass that load and leave its independent guest pin stale.
            if (skip_inst[first_idx] || mem64_to_xmm_gpr[first_idx] >= 0 ||
                fn.insts[base + first_idx].opcode != O(Op::A64ReadMemory64)) continue;
            const auto [b1, d1] = split_mem_addr(fn.insts[base + first_idx]);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;
            u32 u_set1 = ~0u;
            int g_lo = -1;
            for (u32 u : users[first_idx]) {
                const InstRec& ui = fn.insts[u];
                if (ui.opcode == O(Op::A64SetX) && !skip_set[u - base]) {
                    const int gg = GuestGprOf(ui);
                    if (gg >= 0 && gpr_xmm_pin[gg] >= 0 && gpr_xmm_pin[gg] < 16 && gpr_xmm_lane[gg] == 0 && gpr_xmm_partner[gg] >= 0) {
                        u_set1 = u;
                        g_lo = gg;
                        break;
                    }
                }
            }
            if (g_lo < 0) continue;
            const int g_hi = gpr_xmm_partner[g_lo];
            const int hx = gpr_xmm_pin[g_lo];

            for (u32 second_idx = first_idx + 1; second_idx < n; ++second_idx) {
                const u16 o2 = fn.insts[base + second_idx].opcode;
                if (is_mem_write(o2) || orders_memory(fn.insts[base + second_idx])) break;
                if (skip_inst[second_idx] || mem64_to_xmm_gpr[second_idx] >= 0 || o2 != O(Op::A64ReadMemory64)) continue;
                const auto [b2, d2] = split_mem_addr(fn.insts[base + second_idx]);
                if (b2 != b1 || d2 != d1 + 8) continue;
                u32 u_set2 = ~0u;
                for (u32 u : users[second_idx]) {
                    const InstRec& ui = fn.insts[u];
                    if (ui.opcode == O(Op::A64SetX) && !skip_set[u - base] && GuestGprOf(ui) == g_hi) {
                        u_set2 = u;
                        break;
                    }
                }
                if (u_set2 == ~0u) continue;
                // Verify neither g_lo nor g_hi has an earlier live alias clobbered at first_idx,
                // is read before its SetX, or is overwritten before max(last[first_idx], last[second_idx])
                bool ok = true;
                for (u32 j = 0; ok && j < first_idx; ++j) {
                    const InstRec& pj = fn.insts[base + j];
                    const int pgg = GuestGprOf(pj);
                    if (last[j] > static_cast<int>(first_idx) &&
                        ((pj.opcode == O(Op::A64GetX) && (pgg == g_lo || pgg == g_hi) && alias_ok[j]) ||
                         ldp_pair[j].hx == hx)) {
                        ok = false;
                    }
                    if (pj.opcode == O(Op::A64SetX) && (pgg == g_lo || pgg == g_hi) && realias_set[j] &&
                        pj.args[1].kind == 1 && pj.args[1].ref >= base && pj.args[1].ref < base + n &&
                        last[pj.args[1].ref - base] > static_cast<int>(first_idx)) {
                        ok = false;
                    }
                }
                for (u32 j = first_idx + 1; ok && j < u_set1 - base; ++j) {
                    if (GuestGprOf(fn.insts[base + j]) == g_lo) ok = false;
                }
                for (u32 j = first_idx + 1; j < u_set2 - base; ++j) {
                    if (GuestGprOf(fn.insts[base + j]) == g_hi) ok = false;
                }
                const int end_live = std::max(last[first_idx], last[second_idx]);
                for (int j = static_cast<int>(first_idx) + 1; ok && j <= end_live && j < static_cast<int>(n); ++j) {
                    const u32 gj = base + static_cast<u32>(j);
                    if (gj == u_set1 || gj == u_set2) continue;
                    const InstRec& wr = fn.insts[gj];
                    if (IsGuestWrite(wr) && (GuestGprOf(wr) == g_lo || GuestGprOf(wr) == g_hi)) {
                        ok = false;
                    }
                }
                if (ok && readable_at(b1, first_idx)) {
                    ldp_pair[first_idx] = LdpPair{static_cast<s8>(hx), static_cast<s32>(second_idx), static_cast<s32>(d1), b1};
                    skip_inst[second_idx] = true;
                    skip_set[u_set1 - base] = true;
                    skip_set[u_set2 - base] = true;
                    use(b1, static_cast<int>(first_idx));
                    break;
                }
            }
        }

        // Pass B: Match 128-bit STP pairs (WriteMemory64 + WriteMemory64 at [base+disp], [base+disp+8])
        for (u32 first_idx = 0; first_idx < n; ++first_idx) {
            if (skip_inst[first_idx] || fn.insts[base + first_idx].opcode != O(Op::A64WriteMemory64) || stp_pair[first_idx].hx >= 0) continue;
            const InstRec& i1 = fn.insts[base + first_idx];
            if (i1.args[3].imm == 5 || i1.args[3].imm == 6) continue;
            if (!(i1.flags & InstWriteTrackSkip)) continue;  // must be grouped with second_idx (or later)
            if (i1.args[2].kind != 1) continue;
            const u32 v1 = i1.args[2].ref;
            if (v1 < base || v1 >= base + n) continue;
            int hx = -1, g_lo = -1, g_hi = -1;
            bool from_ldp = false;
            if (ldp_pair[v1 - base].hx >= 0) {
                hx = ldp_pair[v1 - base].hx;
                from_ldp = true;
                for (const XmmGprPin& xp : xmm_gpr_pins) {
                    if (xp.host_xmm == hx) {
                        g_lo = xp.g_lo;
                        g_hi = xp.g_hi;
                        break;
                    }
                }
            } else if (fn.insts[v1].opcode == O(Op::A64GetX) && alias_ok[v1 - base]) {
                const int gg = GuestGprOf(fn.insts[v1]);
                if (gg >= 0 && gpr_xmm_pin[gg] >= 0 && gpr_xmm_pin[gg] < 16 && gpr_xmm_lane[gg] == 0 && gpr_xmm_partner[gg] >= 0) {
                    hx = gpr_xmm_pin[gg];
                    g_lo = gg;
                    g_hi = gpr_xmm_partner[gg];
                }
            }
            if (hx < 0) continue;
            const auto [b1, d1] = split_mem_addr(i1);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;

            for (u32 second_idx = first_idx + 1; second_idx < n; ++second_idx) {
                const InstRec& i2 = fn.insts[base + second_idx];
                const u16 o2 = i2.opcode;
                if (is_mem_read(o2) || orders_memory(i2)) break;
                if (IsGuestWrite(i2) && (GuestGprOf(i2) == g_lo || GuestGprOf(i2) == g_hi)) break;
                if (is_mem_write(o2)) {
                    if (!skip_inst[second_idx] && o2 == O(Op::A64WriteMemory64) && stp_pair[second_idx].hx < 0 &&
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
                            CanFoldMem(i2, static_cast<s32>(d2), 16, true) && readable_at(b1, second_idx)) {
                            skip_inst[first_idx] = true;
                            stp_pair[second_idx] = StpPair{static_cast<s8>(hx), static_cast<s32>(d1), b1};
                            use(b1, static_cast<int>(second_idx));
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
        for (u32 first_idx = 0; first_idx < n; ++first_idx) {
            if (skip_inst[first_idx] || fn.insts[base + first_idx].opcode != O(Op::A64ReadMemory64) || xmm_class[first_idx] ||
                ldp_pair[first_idx].hx >= 0 || mem64_to_xmm_gpr[first_idx] >= 0) continue;
            if (users[first_idx].size() != 1 || is_term_arg(base + first_idx)) continue;
            const u32 u_set1 = users[first_idx][0];
            if (u_set1 <= base + first_idx || u_set1 >= base + n || skip_set[u_set1 - base]) continue;
            const InstRec& s1 = fn.insts[u_set1];
            if (s1.opcode != O(Op::A64SetX) || s1.args[1].kind != 1 || s1.args[1].ref != base + first_idx) continue;
            const int g1 = GuestGprOf(s1);
            if (g1 < 0 || g1 >= 31 || gpr_pin[g1] >= 0 || gpr_xmm_pin[g1] >= 0) continue;
            const auto [b1, d1] = split_mem_addr(fn.insts[base + first_idx]);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;

            for (u32 second_idx = first_idx + 1; second_idx < n; ++second_idx) {
                const u16 o2 = fn.insts[base + second_idx].opcode;
                if (is_mem_write(o2) || orders_memory(fn.insts[base + second_idx])) break;
                if (skip_inst[second_idx] || o2 != O(Op::A64ReadMemory64) || xmm_class[second_idx] ||
                    ldp_pair[second_idx].hx >= 0 || mem64_to_xmm_gpr[second_idx] >= 0) continue;
                const auto [b2, d2] = split_mem_addr(fn.insts[base + second_idx]);
                if (b2 != b1 || d2 != d1 + 8) continue;
                if (users[second_idx].size() != 1 || is_term_arg(base + second_idx)) continue;
                const u32 u_set2 = users[second_idx][0];
                if (u_set2 <= base + second_idx || u_set2 >= base + n || skip_set[u_set2 - base]) continue;
                const InstRec& s2 = fn.insts[u_set2];
                if (s2.opcode != O(Op::A64SetX) || s2.args[1].kind != 1 || s2.args[1].ref != base + second_idx) continue;
                const int g2 = GuestGprOf(s2);
                if (g2 < 0 || g2 >= 31 || gpr_pin[g2] >= 0 || gpr_xmm_pin[g2] >= 0) continue;
                if (g2 != g1 + 1 && g1 != g2 + 1) continue;
                const u32 max_set = std::max(u_set1, u_set2) - base;
                bool ok = true;
                for (u32 j = first_idx + 1; j <= max_set; ++j) {
                    const u32 gj = base + j;
                    if (gj == u_set1 || gj == u_set2) continue;
                    const int gg = GuestGprOf(fn.insts[gj]);
                    if (gg == g1 || gg == g2) {
                        ok = false;
                        break;
                    }
                }
                if (ok && readable_at(b1, first_idx)) {
                    ldp_mem_pair[first_idx] = MemGprPair{static_cast<s8>(std::min(g1, g2)), g1 > g2, static_cast<s32>(d1), b1, static_cast<s32>(second_idx)};
                    skip_inst[second_idx] = true;
                    skip_set[u_set1 - base] = true;
                    skip_set[u_set2 - base] = true;
                    use(b1, static_cast<int>(first_idx));
                    break;
                }
            }
        }

        // Pass D: Unpinned adjacent STP (GetX(g1), GetX(g2) -> WriteMemory64 + WriteMemory64 with |g1-g2| == 1)
        for (u32 first_idx = 0; first_idx < n; ++first_idx) {
            if (skip_inst[first_idx] || fn.insts[base + first_idx].opcode != O(Op::A64WriteMemory64) ||
                stp_pair[first_idx].hx >= 0 || stp_mem_pair[first_idx].g_lo >= 0) continue;
            const InstRec& i1 = fn.insts[base + first_idx];
            if (i1.args[3].imm == 5 || i1.args[3].imm == 6) continue;
            if (!(i1.flags & InstWriteTrackSkip)) continue;
            if (i1.args[2].kind != 1) continue;
            const u32 v1 = i1.args[2].ref;
            if (v1 < base || v1 >= base + first_idx || skip_inst[v1 - base]) continue;
            if (fn.insts[v1].opcode != O(Op::A64GetX)) continue;
            const int g1 = GuestGprOf(fn.insts[v1]);
            if (g1 < 0 || g1 >= 31 || gpr_pin[g1] >= 0 || gpr_xmm_pin[g1] >= 0) continue;
            const auto [b1, d1] = split_mem_addr(i1);
            if (b1 == ~0u || d1 < INT32_MIN || d1 > INT32_MAX) continue;

            for (u32 second_idx = first_idx + 1; second_idx < n; ++second_idx) {
                const InstRec& i2 = fn.insts[base + second_idx];
                const u16 o2 = i2.opcode;
                if (is_mem_read(o2) || orders_memory(i2)) break;
                if (IsGuestWrite(i2) && GuestGprOf(i2) == g1) break;
                if (is_mem_write(o2)) {
                    if (!skip_inst[second_idx] && o2 == O(Op::A64WriteMemory64) && stp_pair[second_idx].hx < 0 &&
                        stp_mem_pair[second_idx].g_lo < 0 &&
                        i2.args[3].imm != 5 && i2.args[3].imm != 6 && i2.args[2].kind == 1) {
                        const u32 v2 = i2.args[2].ref;
                        const auto [b2, d2] = split_mem_addr(i2);
                        if (v2 >= base && v2 < base + second_idx && !skip_inst[v2 - base] &&
                            fn.insts[v2].opcode == O(Op::A64GetX) && b2 == b1 && d2 == d1 + 8 &&
                            d2 >= INT32_MIN && d2 <= INT32_MAX && CanFoldMem(i2, static_cast<s32>(d2), 16, true)) {
                            const int g2 = GuestGprOf(fn.insts[v2]);
                            if (g2 >= 0 && g2 < 31 && gpr_pin[g2] < 0 && gpr_xmm_pin[g2] < 0 &&
                                (g2 == g1 + 1 || g1 == g2 + 1)) {
                                bool ok = true;
                                for (u32 j = v1 - base + 1; j <= second_idx && ok; ++j) {
                                    if (IsGuestWrite(fn.insts[base + j]) && GuestGprOf(fn.insts[base + j]) == g1) ok = false;
                                }
                                for (u32 j = v2 - base + 1; j <= second_idx && ok; ++j) {
                                    if (IsGuestWrite(fn.insts[base + j]) && GuestGprOf(fn.insts[base + j]) == g2) ok = false;
                                }
                                if (ok && readable_at(b1, second_idx)) {
                                    skip_inst[first_idx] = true;
                                    stp_mem_pair[second_idx] = MemGprPair{static_cast<s8>(std::min(g1, g2)), g1 > g2, static_cast<s32>(d1), b1, -1};
                                    use(b1, static_cast<int>(second_idx));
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

    // Direct-to-pin targeting: unpinned Get/ReadMemory -> SetX/W/SP(pinned), ReadMemory32/64/128/FP -> SetS/D/Q(pinned)
    // Also fold single-use VectorGetElement8/16/32/64 directly into A64WriteMemory8/16/32/64 via vpextr* [mem].
    for (u32 k = 0; k < n; ++k) {
        if (skip_inst[k] || stp_pair[k].hx >= 0 || stp_mem_pair[k].g_lo >= 0) continue;
        const InstRec& i = fn.insts[base + k];
        const u16 o = i.opcode;
        u16 want_get = 0;
        u8 max_lane = 0;
        if (o == O(Op::A64WriteMemory8)) { want_get = O(Op::VectorGetElement8); max_lane = 16; }
        else if (o == O(Op::A64WriteMemory16)) { want_get = O(Op::VectorGetElement16); max_lane = 8; }
        else if (o == O(Op::A64WriteMemory32)) { want_get = O(Op::VectorGetElement32); max_lane = 4; }
        else if (o == O(Op::A64WriteMemory64)) { want_get = O(Op::VectorGetElement64); max_lane = 2; }
        else continue;
        if (i.args[3].imm == 5 || i.args[3].imm == 6) continue;  // ordered stores keep xchg path
        if (i.args[2].kind != 1) continue;
        const u32 v = i.args[2].ref;
        if (v < base || v >= base + k) continue;
        const u32 vk = v - base;
        if (skip_inst[vk] || skip_vec_op[vk] || users[vk].size() != 1) continue;
        if (b.term_value != ~0u && fn.insts[b.term_value].args[0].kind == 1 && fn.insts[b.term_value].args[0].ref == v) continue;
        if (i.args[1].kind == 1 && i.args[1].ref == v) continue;
        if (i.args[1].kind == 1 && i.args[1].ref >= base && i.args[1].ref < base + n &&
            addr_fold[i.args[1].ref - base].base_ref == v) continue;
        const InstRec& vi = fn.insts[v];
        if (vi.opcode != want_get || vi.args[0].kind != 1) continue;
        const u8 lane = static_cast<u8>(vi.args[1].imm);
        if (lane >= max_lane) continue;
        // Skip lane 0 of 32/64 when already in XMM class (vmovd/vmovq handles it directly)
        if ((o == O(Op::A64WriteMemory32) || o == O(Op::A64WriteMemory64)) && lane == 0 && xmm_class[vk]) continue;
        const u32 vec_ref = vi.args[0].ref;
        if (vec_ref < base || vec_ref >= v || skip_inst[vec_ref - base] || skip_vec_op[vec_ref - base]) continue;
        if (readable_at(vec_ref, k)) {
            store_lane_fold[k] = StoreLaneFold{vec_ref, lane};
            skip_inst[vk] = true;
            use(vec_ref, static_cast<int>(k));
        }
    }
    for (u32 k = 0; k + 1 < n; ++k) {
        if (skip_inst[k] || skip_set[k + 1]) continue;
        const InstRec& i = fn.insts[base + k];
        const InstRec& set_inst = fn.insts[base + k + 1];
        const u16 o = i.opcode;
        const u16 so = set_inst.opcode;
        if (!xmm_class[k] && (so == O(Op::A64SetX) || so == O(Op::A64SetW) || so == O(Op::A64SetSP))) {
            const int va = so == O(Op::A64SetSP) ? 0 : 1;
            const int sgg = GuestGprOf(set_inst);
            if (sgg >= 0 && gpr_pin[sgg] >= 0 && set_inst.args[va].kind == 1 && set_inst.args[va].ref == base + k) {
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
                   set_inst.args[1].kind == 1 && set_inst.args[1].ref == base + k) {
            const int sq = static_cast<int>(set_inst.args[0].imm);
            if (sq >= 0 && sq < 32 && q_pin[sq] >= 0) {
                const bool is_vec_fp = so == O(Op::A64SetQ) && opts.fast_nan &&
                                       (o == O(Op::FPVectorAdd32) || o == O(Op::FPVectorAdd64) ||
                                        o == O(Op::FPVectorSub32) || o == O(Op::FPVectorSub64) ||
                                        o == O(Op::FPVectorMul32) || o == O(Op::FPVectorMul64));
                const bool is_scalar_fp =
                    xmm_class[k] &&
                    (((so == O(Op::A64SetS) && xmm_zext_bits[k] <= 32) &&
                      (o == O(Op::FPNeg32) || o == O(Op::FPAbs32) ||
                       (opts.fast_nan && fp_mem_fold[k].load_ref == ~0u &&
                        (o == O(Op::FPAdd32) || o == O(Op::FPSub32) || o == O(Op::FPMul32) ||
                         o == O(Op::FPDiv32) || o == O(Op::FPSqrt32))))) ||
                     ((so == O(Op::A64SetD) && xmm_zext_bits[k] <= 64) &&
                      (o == O(Op::FPNeg64) || o == O(Op::FPAbs64) ||
                       (opts.fast_nan && fp_mem_fold[k].load_ref == ~0u &&
                        (o == O(Op::FPAdd64) || o == O(Op::FPSub64) || o == O(Op::FPMul64) ||
                         o == O(Op::FPDiv64) || o == O(Op::FPSqrt64))))));
                const bool is_mem_q = (so == O(Op::A64SetQ) && o == O(Op::A64ReadMemory128)) ||
                                      (so == O(Op::A64SetD) && o == O(Op::A64ReadMemory64) && xmm_class[k]) ||
                                      (so == O(Op::A64SetS) && o == O(Op::A64ReadMemory32) && xmm_class[k]);
                if (is_mem_q || is_vec_fp || is_scalar_fp) {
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
                   skip_xmm_zext[k + 1] && set_inst.args[0].kind == 1 && set_inst.args[0].ref == base + k &&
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
    PlanDirectResults();
#if NXEMU_AOT_INVARIANTS
    VerifyBlockInvariants(bi);
#endif
}

// A result that a pinned guest register gets later in the block is computed there, unless something still needs
// the old value of that register or touches it in between. So are the operands that an operation overwrites.
void OwnCompiler::PlanDirectResults() {
    const u32 n = blk->num_insts;
    enum class Kind : u8 { None, Any, First, Either, Select };  // which operand may be the old value of the register
    const auto kind_of = [&](const InstRec& i) {
        switch (static_cast<Op>(i.opcode)) {
        case Op::A64GetX: case Op::A64GetW:
            return Kind::None;
        case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64:
        case Op::UnsignedMultiplyHigh64:
            return Kind::Any;
        case Op::Add32: case Op::Add64:
            return IsImm(i, 2) && Imm(i, 2) == 0 ? Kind::Either : Kind::First;  // SwapsOperands
        case Op::And32: case Op::And64: case Op::Or32: case Op::Or64: case Op::Eor32: case Op::Eor64: case Op::Mul32: case Op::Mul64:
            return Kind::Either;
        case Op::Sub32: case Op::Sub64: case Op::AndNot32: case Op::AndNot64: case Op::Not32: case Op::Not64:
        case Op::ReplicateBit32: case Op::ReplicateBit64: case Op::RotateRightMasked32: case Op::RotateRightMasked64:
        case Op::LogicalShiftLeft32: case Op::LogicalShiftLeft64: case Op::LogicalShiftRight32: case Op::LogicalShiftRight64:
        case Op::ArithmeticShiftRight32: case Op::ArithmeticShiftRight64: case Op::RotateRight32: case Op::RotateRight64:
        case Op::LogicalShiftLeftMasked32: case Op::LogicalShiftLeftMasked64: case Op::LogicalShiftRightMasked32:
        case Op::LogicalShiftRightMasked64: case Op::ArithmeticShiftRightMasked32: case Op::ArithmeticShiftRightMasked64:
        case Op::IsZero32: case Op::IsZero64: case Op::TestBit:
        case Op::LeastSignificantWord: case Op::LeastSignificantHalf: case Op::LeastSignificantByte: case Op::MostSignificantWord:
        case Op::MostSignificantBit: case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong: case Op::ZeroExtendHalfToWord:
        case Op::ZeroExtendHalfToLong: case Op::ZeroExtendWordToLong: case Op::SignExtendByteToWord: case Op::SignExtendHalfToWord:
        case Op::SignExtendByteToLong: case Op::SignExtendHalfToLong: case Op::SignExtendWordToLong:
        case Op::ExtractRegister32: case Op::ExtractRegister64: case Op::ByteReverseHalf: case Op::ByteReverseWord:
        case Op::ByteReverseDual: case Op::CountLeadingZeros32: case Op::CountLeadingZeros64: case Op::Pack2x32To1x64:
            return Kind::First;
        case Op::ConditionalSelect32: case Op::ConditionalSelect64:
            return Kind::Select;
        default:
            return Kind::None;
        }
    };
    const auto is_get = [](u16 o) { return o == O(Op::A64GetX) || o == O(Op::A64GetW) || o == O(Op::A64GetSP); };
    // Result k in the register of guest register gg, which gets it at `set`
    const auto plan = [&](u32 k, int gg, u32 set) {
        const InstRec& i = fn.insts[base + k];
        const Kind kind = kind_of(i);
        if ((kind == Kind::None && !is_get(i.opcode)) || skip_inst[k] || xmm_class[k] || def_pin[k] >= 0 || inplace_pin[k] >= 0 ||
            lea_pin[k] >= 0 || direct_pin_gpr[k] >= 0 || rmw_mem_gpr[k] >= 0 || mem64_to_xmm_gpr[k] >= 0 || ldp_pair[k].hx >= 0 ||
            ldp_mem_pair[k].g_lo >= 0 || addr_folded_only[k] || static_cast<s32>(base + k) == checkbit_fused) {
            return false;
        }
        if (is_get(i.opcode) && gpr_pin[GuestGprOf(i)] >= 0) return false;  // an alias or a copy
        for (u32 j = 0; j < set; ++j) {
            const InstRec& w = fn.insts[base + j];
            if (GuestGprOf(w) != gg && (j <= k || !MayStop(w.opcode))) continue;
            if (j > k) return false;
            if (GuestGprOf(w) != gg || (is_get(w.opcode) && !alias_ok[j])) continue;  // a read that is a copy already
            // The old value: read here, or written here by an instruction that also uses it later
            const ArgRec& written = WrittenValue(w);
            const u32 v = is_get(w.opcode) ? j : written.kind == 1 && written.ref >= base ? written.ref - base : n;
            if (v >= n || last[v] < static_cast<int>(k)) continue;
            if (last[v] > static_cast<int>(k) || kind == Kind::None) return false;
            const auto reads = [&](int a) { return i.args[a].kind == 1 && i.args[a].ref == base + v; };
            if (kind == Kind::First && (!reads(0) || (i.nargs > 1 && reads(1)))) return false;
            if (kind == Kind::Either && reads(0) == reads(1)) return false;
            if (kind == Kind::Select && reads(1) == reads(2)) return false;
        }
        def_pin[k] = gpr_pin[gg];
        return true;
    };
    for (u32 u = 0; u < n; ++u) {
        const InstRec& set = fn.insts[base + u];
        if (set.opcode != O(Op::A64SetX) && set.opcode != O(Op::A64SetW) && set.opcode != O(Op::A64SetSP)) continue;
        const int gg = GuestGprOf(set);
        const ArgRec& v = WrittenValue(set);
        if (skip_set[u] || sunk_add_at_set[u] >= 0 || gpr_pin[gg] < 0 || v.kind != 1 || v.ref < base || v.ref >= base + u) continue;
        u32 k = v.ref - base;
        if (last[k] > static_cast<int>(u) && !realias_set[u]) continue;
        for (u32 end = u; plan(k, gg, end);) {
            const InstRec& i = fn.insts[base + k];
            const Kind kind = kind_of(i);
            if ((kind != Kind::First && kind != Kind::Either) || i.args[0].kind != 1 || i.args[0].ref < base) break;
            const u32 a = i.args[0].ref - base;
            if (a >= k || last[a] != static_cast<int>(k)) break;
            end = k;
            k = a;
        }
    }

    // The same for vectors. No operand may be the old value: NaN checks may need it after the result.
    const auto plan_vector = [&](u32 k, int q, u32 set) {
        const InstRec& i = fn.insts[base + k];
        const bool get = GuestQOf(i) >= 0 && !IsGuestWrite(i);
        if ((!xmm_class[k] && !(i.type & kU128)) || IsZeroVec(base + k) || skip_inst[k] || skip_vec_op[k] || direct_pin_q[k] >= 0 ||
            def_xpin[k] >= 0 || mem64_to_xmm_gpr[k] >= 0 || ldp_pair[k].hx >= 0 || ldp_mem_pair[k].g_lo >= 0 ||
            (get && q_pin[GuestQOf(i)] >= 0) || GuestGprOf(i) >= 0) {
            return false;
        }
        for (u32 j = 0; j < set; ++j) {
            const InstRec& w = fn.insts[base + j];
            if (GuestQOf(w) != q) {
                if (j > k && MayStop(w.opcode)) return false;
                continue;
            }
            if (j > k) return false;
            const u32 v = !IsGuestWrite(w) ? j : w.args[1].kind == 1 && w.args[1].ref >= base ? w.args[1].ref - base : n;
            if (v < n && last[v] >= static_cast<int>(k)) return false;
        }
        def_xpin[k] = q_pin[q];
        return true;
    };
    for (u32 u = 0; u < n; ++u) {
        const InstRec& set = fn.insts[base + u];
        const int q = GuestQOf(set);
        if (q < 0 || !IsGuestWrite(set) || skip_set[u] || q_pin[q] < 0) continue;
        const ArgRec& v = set.args[1];
        if (v.kind != 1 || v.ref < base || v.ref >= base + u) continue;
        u32 k = v.ref - base;
        const int bits = set.opcode == O(Op::A64SetQ) ? 128 : set.opcode == O(Op::A64SetD) ? 64 : 32;
        if (xmm_zext_bits[k] > bits || (last[k] > static_cast<int>(u) && !realias_set[u])) continue;
        for (u32 end = u; plan_vector(k, q, end);) {
            const InstRec& i = fn.insts[base + k];
            const bool rename = (i.opcode == O(Op::ZeroExtendLongToQuad) && skip_xmm_zext[k]) ||
                                (i.opcode == O(Op::ZeroExtendWordToLong) && i.args[0].kind == 1 && xmm_zext_bits[i.args[0].ref - base] <= 32);
            if (!rename || i.args[0].kind != 1 || i.args[0].ref < base) break;
            const u32 a = i.args[0].ref - base;
            if (a >= k || last[a] != static_cast<int>(k)) break;
            end = k;
            k = a;
        }
    }
}

#if NXEMU_AOT_INVARIANTS
void OwnCompiler::VerifyBlockInvariants(size_t bi) const {
    const BlockRec& b = fn.blocks[bi];
    const size_t n = b.num_insts;
    for (size_t k = 0; k < n; ++k) {
        if (skip_inst[k]) {
            AotInvariantCheck(stp_pair[k].hx < 0, "skipped store cannot host stp_pair");
            AotInvariantCheck(stp_mem_pair[k].g_lo < 0, "skipped store cannot host stp_mem_pair");
            AotInvariantCheck(ldp_pair[k].hx < 0, "skipped load cannot host ldp_pair");
            AotInvariantCheck(ldp_mem_pair[k].g_lo < 0, "skipped load cannot host ldp_mem_pair");
        }
        if (mem64_to_xmm_gpr[k] >= 0) {
            AotInvariantCheck(!skip_inst[k] && ldp_pair[k].hx < 0 && ldp_mem_pair[k].g_lo < 0,
                              "solo XMM load must emit its guest pin write");
            const int g = mem64_to_xmm_gpr[k];
            for (size_t j = 0; j < k; ++j) {
                if (alias_ok[j] && last[j] > static_cast<int>(k)) {
                    const InstRec& prev = fn.insts[base + j];
                    AotInvariantCheck(!(GuestGprOf(prev) == g && !IsGuestWrite(prev)),
                                      "mem64_to_xmm_gpr clobbers an earlier live guest-GPR alias");
                }
            }
        }
        if (ldp_pair[k].hx >= 0) {
            const int hx = ldp_pair[k].hx;
            AotInvariantCheck(ldp_pair[k].k2 > static_cast<s32>(k) && ldp_pair[k].k2 < static_cast<s32>(n),
                              "ldp_pair partner out of block bounds");
            AotInvariantCheck(skip_inst[ldp_pair[k].k2], "ldp_pair partner must be skipped");
            for (size_t j = 0; j < k; ++j) {
                if (alias_ok[j] && last[j] > static_cast<int>(k)) {
                    const InstRec& prev = fn.insts[base + j];
                    const int pg = GuestGprOf(prev);
                    AotInvariantCheck(!(pg >= 0 && !IsGuestWrite(prev) && gpr_xmm_pin[pg] == hx),
                                      "ldp_pair clobbers an earlier live guest-GPR alias");
                }
            }
        }
        if (ldp_mem_pair[k].g_lo >= 0) {
            AotInvariantCheck(ldp_mem_pair[k].k2 > static_cast<s32>(k) && ldp_mem_pair[k].k2 < static_cast<s32>(n),
                              "ldp_mem_pair partner out of block bounds");
            AotInvariantCheck(skip_inst[ldp_mem_pair[k].k2], "ldp_mem_pair partner must be skipped");
        }
    }
}
#endif

}  // namespace NxCpu::Aot::Internal::X64
#endif
