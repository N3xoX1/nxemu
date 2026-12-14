// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Per-block liveness, alias analysis, address folding, and peephole/memory-pair fusion passes.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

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
            for (const ArgRec& a : I(i.args[1].ref).args) {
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
                for (const XmmGprPin& xp : xmm_gpr_pins) {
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
#if NXEMU_AOT_INVARIANTS
    VerifyBlockInvariants(bi);
#endif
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
