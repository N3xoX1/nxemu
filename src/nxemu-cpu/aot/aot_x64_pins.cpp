// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Function-wide register pin selection (global/local GPR & XMM pins) and inter-block flag liveness.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

#include <bit>

namespace NxCpu::Aot::Internal::X64 {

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
        const BlockKind kind = static_cast<BlockKind>(fn.blocks[bi].kind);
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
            if (std::map<u64, std::vector<u64>>::const_iterator it = fn.indirect_targets.find(fn.blocks[bi].end_pc); it != fn.indirect_targets.end()) {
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
        const BlockKind bkind = static_cast<BlockKind>(b.kind);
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
        const BlockKind kind = static_cast<BlockKind>(fn.blocks[bi].kind);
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
                // A guarded switch still has an observable fallback to any
                // address, even when every known successor overwrites a pin.
                const bool indirect = fn.blocks[bi].kind == static_cast<u32>(BlockKind::IndirectJump);
                if (is_call(bi) || indirect || succs[bi].empty() || blk_has_early_exit[bi]) {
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

    // Score local pins by the traffic they remove. A register used once
    // on either side of many calls can be cheaper to leave in guest state.
    // Charge only the stores and reloads the emitter will actually generate.
    if (prune) {
        const auto charge = [&](u32 mask, int weight) {
            for (; mask; mask &= mask - 1) gpr_score[std::countr_zero(mask)] -= weight;
        };
        charge(gpr_live_in[0], 1);
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi] || !is_call(bi)) continue;
            const int weight = in_loop[bi] ? 16 : 1;
            charge(may_def_out[bi], weight);
            for (size_t next : succs[bi]) charge(gpr_live_in[next], weight);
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
            const BlockKind kind = static_cast<BlockKind>(fn.blocks[bi].kind);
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
                if (pair_score[g1][g2] >= 4 && (!prune || gpr_score[g1] + gpr_score[g2] > 0)) {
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
        for (const PairCand& pc : pcands) {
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
            if (eligible_copy64(g) && (!prune || gpr_score[g] > 0)) {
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
        const BlockKind bk = static_cast<BlockKind>(fn.blocks[bi].kind);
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
    const int min_score = has_calls && !prune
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
        for (const std::pair<int, int>& gc : glob_cands) {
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
        for (const LocalGprPin& p : local_gpr_pins) {
            if (p.borrowed_global >= 0 || !p.skip_entry_load) all_skip = false;
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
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
        for (const LocalGprPin& p : local_gpr_pins) {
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
        const BlockRec& b = fn.blocks[k];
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


}  // namespace NxCpu::Aot::Internal::X64
#endif
