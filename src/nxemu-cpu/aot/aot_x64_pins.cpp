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
                } else if (p.opcode == O(Op::FPCompare32) || p.opcode == O(Op::FPCompare64)) {
                    cur = static_cast<s32>(i.args[0].ref);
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
    std::fill(std::begin(gpr_xmm_lane), std::end(gpr_xmm_lane), s8{0});
    std::fill(std::begin(gpr_xmm_partner), std::end(gpr_xmm_partner), s8{-1});
    std::fill(std::begin(q_pin), std::end(q_pin), -1);
    local_gpr_pins.clear();
    local_q_pins.clear();
    xmm_gpr_pins.clear();
    regions.clear();
    block_region.assign(fn.blocks.size(), 0);
    q_live_in.clear();
    q_zext32_in.assign(fn.blocks.size(), 0u);
    q_zext64_in.assign(fn.blocks.size(), 0u);
    excl_interblock_ok.assign(fn.insts.size(), 0u);
    q_may_def_in.clear();
    q_may_def_out.clear();
    q_must_def_out.clear();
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
    blk_reachable = reachable;
    blk_in_loop = in_loop;

    // 1a. Inter-block LL/SC matching: when a non-header block B1 has a single direct predecessor B0
    // ending with LDXR(g_va, bytes) and B1's first exclusive op is STXR(g_va, bytes), skip the
    // redundant kStExclAddr/kStExclSize checks in B1.
    {
        const auto excl_width = [](u16 o) -> int {
            switch (static_cast<Op>(o)) {
            case Op::A64ExclusiveReadMemory8: case Op::A64ExclusiveWriteMemory8: return 1;
            case Op::A64ExclusiveReadMemory16: case Op::A64ExclusiveWriteMemory16: return 2;
            case Op::A64ExclusiveReadMemory32: case Op::A64ExclusiveWriteMemory32: return 4;
            case Op::A64ExclusiveReadMemory64: case Op::A64ExclusiveWriteMemory64: return 8;
            default: return 0;
            }
        };
        const auto va_gpr_of = [&](const BlockRec& b, const InstRec& i) -> int {
            if (i.args[1].kind != 1 || i.args[1].ref < b.first_inst || i.args[1].ref >= b.first_inst + b.num_insts) {
                return -1;
            }
            const InstRec& vi = fn.insts[i.args[1].ref];
            if (vi.opcode == O(Op::A64GetX) || vi.opcode == O(Op::A64GetSP)) {
                return GuestGprOf(vi);
            }
            return -1;
        };
        std::vector<int> blk_tail_excl_bytes(nb, 0);
        std::vector<int> blk_tail_excl_gpr(nb, -1);
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            const BlockRec& b = fn.blocks[bi];
            const BlockKind bk = static_cast<BlockKind>(b.kind);
            if (bk != BlockKind::Jump && bk != BlockKind::Cond && bk != BlockKind::CheckBit) continue;
            int ebytes = 0;
            int egpr = -1;
            for (u32 k = 0; k < b.num_insts; ++k) {
                const InstRec& i = fn.insts[b.first_inst + k];
                const u16 o = i.opcode;
                if (o == O(Op::A64ExclusiveReadMemory8) || o == O(Op::A64ExclusiveReadMemory16) ||
                    o == O(Op::A64ExclusiveReadMemory32) || o == O(Op::A64ExclusiveReadMemory64)) {
                    ebytes = excl_width(o);
                    egpr = va_gpr_of(b, i);
                } else if (o == O(Op::A64ExclusiveWriteMemory8) || o == O(Op::A64ExclusiveWriteMemory16) ||
                           o == O(Op::A64ExclusiveWriteMemory32) || o == O(Op::A64ExclusiveWriteMemory64) ||
                           o == O(Op::A64ExclusiveReadMemory128) || o == O(Op::A64ExclusiveWriteMemory128) ||
                           o == O(Op::A64ClearExclusive) || o == O(Op::A64CallSupervisor) ||
                           o == O(Op::A64ExceptionRaised)) {
                    ebytes = 0;
                    egpr = -1;
                } else if (egpr >= 0 && IsGuestWrite(i) && GuestGprOf(i) == egpr) {
                    ebytes = 0;
                    egpr = -1;
                }
            }
            blk_tail_excl_bytes[bi] = ebytes;
            blk_tail_excl_gpr[bi] = egpr;
        }
        for (size_t bi = 1; bi < nb; ++bi) {
            if (!reachable[bi] || is_loop_header[bi] || preds[bi].size() != 1) continue;
            const size_t p = preds[bi][0];
            if (p == bi || blk_tail_excl_bytes[p] == 0 || blk_tail_excl_gpr[p] < 0) continue;
            const int want_bytes = blk_tail_excl_bytes[p];
            const int want_gpr = blk_tail_excl_gpr[p];
            const BlockRec& b = fn.blocks[bi];
            for (u32 k = 0; k < b.num_insts; ++k) {
                const InstRec& i = fn.insts[b.first_inst + k];
                const u16 o = i.opcode;
                if (o == O(Op::A64ExclusiveWriteMemory8) || o == O(Op::A64ExclusiveWriteMemory16) ||
                    o == O(Op::A64ExclusiveWriteMemory32) || o == O(Op::A64ExclusiveWriteMemory64)) {
                    if (excl_width(o) == want_bytes && va_gpr_of(b, i) == want_gpr) {
                        excl_interblock_ok[b.first_inst + k] = 1;
                    }
                    break;
                }
                if (o == O(Op::A64ExclusiveReadMemory8) || o == O(Op::A64ExclusiveReadMemory16) ||
                    o == O(Op::A64ExclusiveReadMemory32) || o == O(Op::A64ExclusiveReadMemory64) ||
                    o == O(Op::A64ExclusiveReadMemory128) || o == O(Op::A64ExclusiveWriteMemory128) ||
                    o == O(Op::A64ClearExclusive) || o == O(Op::A64CallSupervisor) ||
                    o == O(Op::A64ExceptionRaised)) {
                    break;
                }
                if (IsGuestWrite(i) && GuestGprOf(i) == want_gpr) {
                    break;
                }
            }
        }
    }

    // 1b. Forward CFG dataflow for Q registers guaranteed to have upper 96 (z32) or 64 (z64) bits == 0.
    {
        std::vector<u32> gen32(nb, 0u), kill32(nb, 0u);
        std::vector<u32> gen64(nb, 0u), kill64(nb, 0u);
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            const BlockRec& b = fn.blocks[bi];
            u32 g32 = 0u, k32 = 0u, g64 = 0u, k64 = 0u;
            for (u32 k = 0; k < b.num_insts; ++k) {
                const InstRec& i = fn.insts[b.first_inst + k];
                const u16 o = i.opcode;
                if (o == O(Op::A64SetS)) {
                    const u32 bit = 1u << static_cast<u32>(i.args[0].imm);
                    g32 |= bit; k32 &= ~bit;
                    g64 |= bit; k64 &= ~bit;
                } else if (o == O(Op::A64SetD)) {
                    const u32 bit = 1u << static_cast<u32>(i.args[0].imm);
                    g32 &= ~bit; k32 |= bit;
                    g64 |= bit;  k64 &= ~bit;
                } else if (o == O(Op::A64SetQ)) {
                    const u32 bit = 1u << static_cast<u32>(i.args[0].imm);
                    bool is_z32 = false, is_z64 = false;
                    if (i.args[1].kind == 1 && i.args[1].ref >= b.first_inst &&
                        i.args[1].ref < b.first_inst + k) {
                        const u16 so = fn.insts[i.args[1].ref].opcode;
                        is_z32 = (so == O(Op::ZeroVector) || so == O(Op::A64ReadMemory32) ||
                                  so == O(Op::VectorReduceAdd32));
                        is_z64 = is_z32 || (so == O(Op::A64ReadMemory64) ||
                                            so == O(Op::ZeroExtendLongToQuad) ||
                                            so == O(Op::VectorZeroUpper) ||
                                            so == O(Op::VectorBroadcastLower8) ||
                                            so == O(Op::VectorBroadcastLower16) ||
                                            so == O(Op::VectorBroadcastLower32) ||
                                            so == O(Op::VectorBroadcastElementLower8) ||
                                            so == O(Op::VectorBroadcastElementLower16) ||
                                            so == O(Op::VectorBroadcastElementLower32) ||
                                            so == O(Op::VectorExtractLower) ||
                                            so == O(Op::FPVectorPairedAddLower32) ||
                                            so == O(Op::VectorPairedAddLower8) ||
                                            so == O(Op::VectorPairedAddLower16) ||
                                            so == O(Op::VectorPairedAddLower32) ||
                                            so == O(Op::VectorDeinterleaveEvenLower16) ||
                                            so == O(Op::VectorDeinterleaveOddLower16) ||
                                            so == O(Op::VectorNarrow32));
                    }
                    if (is_z32) { g32 |= bit; k32 &= ~bit; } else { g32 &= ~bit; k32 |= bit; }
                    if (is_z64) { g64 |= bit; k64 &= ~bit; } else { g64 &= ~bit; k64 |= bit; }
                } else if (o == O(Op::A64CallSupervisor) || o == O(Op::A64ExceptionRaised)) {
                    g32 = 0u; k32 = ~0u;
                    g64 = 0u; k64 = ~0u;
                }
            }
            const BlockKind bk = static_cast<BlockKind>(b.kind);
            if (bk == BlockKind::Call || bk == BlockKind::CallIndirect) {
                g32 = 0u; k32 = ~0u;
                g64 = 0u; k64 = ~0u;
            }
            gen32[bi] = g32; kill32[bi] = k32;
            gen64[bi] = g64; kill64[bi] = k64;
        }
        std::vector<u32> out32(nb, 0u), out64(nb, 0u);
        out32[0] = gen32[0];
        out64[0] = gen64[0];
        for (size_t bi = 1; bi < nb; ++bi) {
            if (reachable[bi]) {
                q_zext32_in[bi] = ~0u;
                q_zext64_in[bi] = ~0u;
                out32[bi] = ~kill32[bi] | gen32[bi];
                out64[bi] = ~kill64[bi] | gen64[bi];
            }
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t bi = 0; bi < nb; ++bi) {
                if (!reachable[bi]) continue;
                if (bi > 0) {
                    u32 in32 = ~0u, in64 = ~0u;
                    for (size_t p : preds[bi]) {
                        if (!reachable[p]) continue;
                        in32 &= out32[p];
                        in64 &= out64[p];
                    }
                    if (preds[bi].empty()) { in32 = 0u; in64 = 0u; }
                    if (in32 != q_zext32_in[bi] || in64 != q_zext64_in[bi]) {
                        q_zext32_in[bi] = in32;
                        q_zext64_in[bi] = in64;
                        changed = true;
                    }
                }
                const u32 nout32 = (q_zext32_in[bi] & ~kill32[bi]) | gen32[bi];
                const u32 nout64 = (q_zext64_in[bi] & ~kill64[bi]) | gen64[bi];
                if (nout32 != out32[bi] || nout64 != out64[bi]) {
                    out32[bi] = nout32;
                    out64[bi] = nout64;
                    changed = true;
                }
            }
        }
    }

    // 2. Scan instructions: FP/SIMD presence, per-block use/def masks, scratch pressure, and weighted register scores
    bool fn_has_xmm = false;
    int min_free_gpr_needed = spare_scratch ? 4 : 3;
    int min_free_xmm_needed = spare_scratch ? 7 : 4;
    std::vector<u32> blk_use(nb, 0), blk_def(nb, 0);
    std::vector<u32> blk_q_use(nb, 0), blk_q_def(nb, 0);
    std::vector<bool> blk_has_early_exit(nb, false);
    int global_used[32] = {};
    int global_loop_used[32] = {};
    int gpr_score[32] = {};
    int gpr_loop_score[32] = {};
    int copy64_score[32] = {};
    int other_score[32] = {};
    bool gpr_written[32] = {};
    int global_q_used[32] = {};
    int global_q_loop_used[32] = {};
    int q_score[32] = {};
    int q_loop_score[32] = {};
    bool q_written[32] = {};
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
        u32 q_def_so_far = 0;
        for (u32 k = 0; k < bn; ++k) {
            const InstRec& i = fn.insts[bfirst + k];
            const u16 o = i.opcode;
            // Track peak simultaneous free-register pressure so extra local pins never starve lowering.
            if (o == O(Op::CRC32ISO8) || o == O(Op::CRC32ISO16) || o == O(Op::CRC32ISO32) || o == O(Op::CRC32ISO64) ||
                o == O(Op::A64ExclusiveWriteMemory8) || o == O(Op::A64ExclusiveWriteMemory16) ||
                o == O(Op::A64ExclusiveWriteMemory32) || o == O(Op::A64ExclusiveWriteMemory64) ||
                o == O(Op::A64ExclusiveWriteMemory128) || o == O(Op::A64ExclusiveReadMemory128) ||
                ((o == O(Op::Add32) || o == O(Op::Add64) || o == O(Op::Sub32) || o == O(Op::Sub64)) &&
                 i.args[2].kind == 1)) {
                min_free_gpr_needed = 4;
            }
            if (o == O(Op::VectorTableLookup128) || o == O(Op::VectorTableLookup64) || o == O(Op::VectorReverseBits)) {
                min_free_xmm_needed = 7;
            } else if (min_free_xmm_needed < 6 &&
                       (o == O(Op::FPVectorFromSignedFixed32) || o == O(Op::FPVectorFromUnsignedFixed32) ||
                        o == O(Op::VectorArithmeticVShift32) || o == O(Op::VectorLogicalVShift32) ||
                        o == O(Op::SHA256Hash) || o == O(Op::SHA256MessageSchedule0) ||
                        o == O(Op::SHA256MessageSchedule1) ||
                        (!opts.fast_nan &&
                         (o == O(Op::FPMulAdd32) || o == O(Op::FPMulAdd64) ||
                          o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64) ||
                          o == O(Op::FPVectorMulAdd32) || o == O(Op::FPVectorMulAdd64))))) {
                min_free_xmm_needed = 6;
            } else if (min_free_xmm_needed < 5 &&
                       (o == O(Op::FPMin32) || o == O(Op::FPMin64) || o == O(Op::FPMax32) || o == O(Op::FPMax64) ||
                        o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) ||
                        o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64) ||
                        o == O(Op::FPVectorMin32) || o == O(Op::FPVectorMin64) ||
                        o == O(Op::FPVectorMax32) || o == O(Op::FPVectorMax64) ||
                        o == O(Op::FPVectorMinNumeric32) || o == O(Op::FPVectorMinNumeric64) ||
                        o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64) ||
                        o == O(Op::FPVectorPairedAdd32) || o == O(Op::FPVectorPairedAdd64) ||
                        o == O(Op::FPVectorPairedAddLower32) ||
                        o == O(Op::FPVectorToSignedFixed32) || o == O(Op::FPVectorToUnsignedFixed32) ||
                        o == O(Op::FPVectorRecipStepFused32) || o == O(Op::FPVectorRecipStepFused64) ||
                        o == O(Op::FPVectorRSqrtStepFused32) || o == O(Op::FPVectorRSqrtStepFused64) ||
                        o == O(Op::FPRecipStepFused32) || o == O(Op::FPRecipStepFused64) ||
                        o == O(Op::FPRSqrtStepFused32) || o == O(Op::FPRSqrtStepFused64) ||
                        o == O(Op::VectorPopulationCount))) {
                min_free_xmm_needed = 5;
            }
            const int qq = GuestQOf(i);
            if (qq >= 0 && qq < 32) {
                if (q_pin[qq] >= 0) {
                    global_q_used[qq] += wt;
                    if (in_loop[bi]) global_q_loop_used[qq] += wt;
                } else {
                    const bool is_qwr = IsGuestWrite(i);
                    if (is_qwr) {
                        if (reachable[bi]) q_written[qq] = true;
                        q_def_so_far |= 1u << qq;
                        blk_q_def[bi] |= 1u << qq;
                    } else if (!((q_def_so_far >> qq) & 1u)) {
                        blk_q_use[bi] |= 1u << qq;
                    }
                    q_score[qq] += wt;
                    if (in_loop[bi]) q_loop_score[qq] += wt;
                }
            }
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
                if (reachable[bi]) gpr_written[gg] = true;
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
    // In large multi-branch functions with many scattered calls (e.g. switch arms
    // or cold error paths), discount per-call loop weight so hot callee-saved GPRs
    // are not over-penalized out of free volatile host registers (r10/r9).
    if (prune) {
        int n_reach_calls = 0;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (reachable[bi] && is_call(bi)) ++n_reach_calls;
        }
        const int loop_call_wt = (n_reach_calls <= 3) ? 16 : (n_reach_calls <= 8 ? 8 : 4);
        const auto charge = [&](u32 mask, int weight) {
            for (; mask; mask &= mask - 1) gpr_score[std::countr_zero(mask)] -= weight;
        };
        charge(gpr_live_in[0], 1);
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi] || !is_call(bi)) continue;
            const int weight = in_loop[bi] ? loop_call_wt : 1;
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

    // 3b. Function-wide live_in, may_def_out, and must_def_out dataflow for unpinned guest Q9..Q31
    std::vector<u32> q_plain_live_in(nb, 0);
    for (bool changed = !prune; changed;) {
        changed = false;
        for (size_t bi = nb; bi-- > 0;) {
            u32 out = 0;
            for (size_t s : succs[bi]) {
                out |= q_plain_live_in[s];
            }
            const u32 in = blk_q_use[bi] | (out & ~blk_q_def[bi]);
            if (in != q_plain_live_in[bi]) {
                q_plain_live_in[bi] = in;
                changed = true;
            }
        }
    }
    q_live_in = q_plain_live_in;
    q_may_def_in.assign(nb, 0);
    q_may_def_out.assign(nb, 0);
    q_must_def_out.assign(nb, ~0u);
    q_must_def_out[0] = blk_q_def[0];
    q_may_def_out[0] = blk_q_def[0];
    for (size_t bi = 1; bi < nb; ++bi) {
        if (!reachable[bi]) q_must_def_out[bi] = 0;
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            u32 may_in = 0;
            u32 must_in = (bi == 0) ? 0u : ~0u;
            for (size_t p : preds[bi]) {
                if (!reachable[p]) continue;
                if (prune && is_call(p)) {
                    must_in = 0;
                    continue;
                }
                may_in |= q_may_def_out[p];
                must_in &= q_must_def_out[p];
            }
            q_may_def_in[bi] = may_in;
            const u32 new_may = may_in | blk_q_def[bi];
            const u32 new_must = must_in | blk_q_def[bi];
            if (new_may != q_may_def_out[bi] || new_must != q_must_def_out[bi]) {
                q_may_def_out[bi] = new_may;
                q_must_def_out[bi] = new_must;
                changed = true;
            }
        }
    }
    if (prune) {
        std::fill(q_live_in.begin(), q_live_in.end(), 0);
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t bi = nb; bi-- > 0;) {
                u32 out = 0;
                const bool indirect = fn.blocks[bi].kind == static_cast<u32>(BlockKind::IndirectJump);
                if (is_call(bi) || indirect || succs[bi].empty() || blk_has_early_exit[bi]) {
                    out = q_may_def_out[bi];
                }
                if (!is_call(bi)) {
                    for (size_t next : succs[bi]) out |= q_live_in[next];
                }
                u32 in = blk_q_use[bi] | (out & ~blk_q_def[bi]);
                if (is_loop_header[bi] || bi == 0 || blk_has_early_exit[bi]) in |= q_may_def_in[bi];
                if (in != q_live_in[bi]) {
                    q_live_in[bi] = in;
                    changed = true;
                }
            }
        }
        int n_reach_q_calls = 0;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (reachable[bi] && is_call(bi)) ++n_reach_q_calls;
        }
        const int q_loop_call_wt = (n_reach_q_calls <= 3) ? 16 : (n_reach_q_calls <= 8 ? 8 : 4);
        const auto charge_q = [&](u32 mask, int weight) {
            for (; mask; mask &= mask - 1) q_score[std::countr_zero(mask)] -= weight;
        };
        charge_q(q_live_in[0], 1);
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi] || !is_call(bi)) continue;
            const int weight = in_loop[bi] ? q_loop_call_wt : 1;
            charge_q(q_may_def_out[bi], weight);
            for (size_t next : succs[bi]) charge_q(q_live_in[next], weight);
        }
    }
    u32 q_partial_at_poll = 0;
    if (opts.preempt_check) {
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!is_loop_header[bi]) continue;
            u32 all = bi == 0 ? 0u : ~0u;
            for (size_t p : preds[bi]) all &= q_must_def_out[p];
            q_partial_at_poll |= q_may_def_in[bi] & ~all;
        }
    }
    const auto can_skip_entry_load_q = [&](int q) -> bool {
        if (prune) return !(q_live_in[0] & (1u << q));
        if ((q_partial_at_poll >> q) & 1u) return false;
        if (has_calls || ((q_plain_live_in[0] >> q) & 1u)) return false;
        bool any_may = false, all_must = true;
        for (size_t bi = 0; bi < nb; ++bi) {
            if (!reachable[bi]) continue;
            const BlockKind kind = static_cast<BlockKind>(fn.blocks[bi].kind);
            const bool is_exit = kind == BlockKind::Return || kind == BlockKind::TailCall ||
                                 kind == BlockKind::IndirectJump || kind == BlockKind::Exit ||
                                 blk_has_early_exit[bi];
            if (!is_exit) continue;
            const bool must = ((q_must_def_out[bi] >> q) & 1u) != 0;
            const bool may = ((q_may_def_out[bi] >> q) & 1u) != 0;
            if (may && !must) return false;
            any_may |= may;
            all_must &= must;
        }
        return !any_may || all_must;
    };

    if (fn.byte_loop != ByteLoop::None) return; // the vector probe needs the global pin layout
    // 4. Assign XMM-backed GPR pins (preferring 128-bit LDP/STP pairs) in integer-only functions
    if (!fn_has_xmm && !spare_scratch) {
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
            for (u32 first_idx = 0; first_idx < bn; ++first_idx) {
                const InstRec& i1 = fn.insts[bf + first_idx];
                if (i1.opcode == O(Op::A64ReadMemory64) && read_to_g[first_idx] >= 0) {
                    const auto [b1, d1] = split_raw(bf, bn, i1.args[1]);
                    if (b1 == ~0u) continue;
                    for (u32 second_idx = first_idx + 1; second_idx < bn; ++second_idx) {
                        const InstRec& i2 = fn.insts[bf + second_idx];
                        if (i2.opcode == O(Op::A64WriteMemory8) || i2.opcode == O(Op::A64WriteMemory16) ||
                            i2.opcode == O(Op::A64WriteMemory32) || i2.opcode == O(Op::A64WriteMemory64) ||
                            i2.opcode == O(Op::A64WriteMemory128)) break;
                        if (i2.opcode == O(Op::A64ReadMemory64) && read_to_g[second_idx] >= 0 && read_to_g[second_idx] != read_to_g[first_idx]) {
                            const auto [b2, d2] = split_raw(bf, bn, i2.args[1]);
                            if (b2 == b1 && d2 == d1 + 8) {
                                pair_score[read_to_g[first_idx]][read_to_g[second_idx]] += wt;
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
                    for (u32 second_idx = first_idx + 1; second_idx < bn; ++second_idx) {
                        const InstRec& i2 = fn.insts[bf + second_idx];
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

    // 4b. Assign function-local Q9..Q31 pins (unused global Q0..Q8 borrows first, then free xmm6..4,
    // then low-use global Q0..Q8 borrows in hot loops).
    if (fn_has_xmm) {
        std::vector<int> q_cands;
        const int min_q_score = has_calls && !prune ? std::max(4, 2 * (1 + call_weight_sum)) : (any_loop ? 3 : 4);
        for (int q = 0; q < 32; ++q) {
            if (q_pin[q] < 0 && q_score[q] >= min_q_score) {
                q_cands.push_back(q);
            }
        }
        std::sort(q_cands.begin(), q_cands.end(), [&](int a, int b) {
            return q_score[a] != q_score[b] ? q_score[a] > q_score[b] : a < b;
        });
        if (!q_cands.empty()) {
            // Host XMM pool: (host_xmm, borrowed_global_q or -1)
            std::vector<std::pair<int, int>> xmm_pool;
            // Free XMMs first (xmm6 is Win64 callee-saved; xmm5/xmm4 volatile): zero borrow cost!
            static constexpr int kFreeQPool[3] = {6, 5, 4};
            const int max_free_q = std::min(3, std::max(0, 7 - min_free_xmm_needed));
            for (int fi = 0; fi < max_free_q; ++fi) {
                xmm_pool.push_back({kFreeQPool[fi], -1});
            }
            // Global Q0..Q8 sorted by lowest usage (unused globals work even without loops)
            std::vector<std::pair<int, int>> glob_q_cands;
            for (const auto& [gq, hx] : kGlobalXmmPins) {
                glob_q_cands.push_back({hx, gq});
            }
            std::sort(glob_q_cands.begin(), glob_q_cands.end(), [&](const auto& a, const auto& b) {
                return global_q_used[a.second] != global_q_used[b.second]
                           ? global_q_used[a.second] < global_q_used[b.second]
                           : a.second > b.second;  // prefer borrowing Q8..Q4 before Q0..Q3
            });
            for (const std::pair<int, int>& gc : glob_q_cands) {
                if (global_q_used[gc.second] == 0 || any_loop) {
                    xmm_pool.push_back(gc);
                }
            }
            size_t qpi = 0;
            for (int q : q_cands) {
                while (qpi < xmm_pool.size()) {
                    const auto [host, bglob] = xmm_pool[qpi];
                    if (bglob >= 0) {
                        if (global_q_used[bglob] == 0) {
                            const int min_unused = has_calls ? (6 + 2 * call_weight_sum) : 5;
                            if (!any_loop && q_score[q] < min_unused) {
                                ++qpi;
                                continue;
                            }
                            if (any_loop && q_score[q] < 4 + 2 * call_weight_sum) {
                                ++qpi;
                                continue;
                            }
                        } else {
                            const int min_loop = opts.aggressive_alloc ? 8 : 16;
                            const int borrow_margin = (opts.aggressive_alloc ? 4 : 16) + 4 * call_weight_sum;
                            if (q_loop_score[q] < min_loop || q_score[q] <= global_q_used[bglob] + borrow_margin) {
                                ++qpi;
                                continue;
                            }
                        }
                    }
                    ++qpi;
                    const bool skip_load = can_skip_entry_load_q(q);
                    const bool needs_flush = q_written[q];
                    if (bglob >= 0) {
                        q_pin[bglob] = -1;
                        q_pin[q] = host;
                        local_q_pins.push_back(LocalQPin{q, host, bglob, needs_flush, skip_load});
                    } else {
                        q_pin[q] = host;
                        xmm_local_pin_mask |= 1u << host;
                        local_q_pins.push_back(LocalQPin{q, host, -1, needs_flush, skip_load});
                    }
                    break;
                }
            }
        }
    }

    // 5. Assign function-local GPR pins (r11, r10, optionally r9, plus unused/low-use global pins)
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

    // Pool: free volatile regs r11, r10 (and r9 for hot candidates when scratch pressure <= 3),
    // then unused global pins (any function) and low-use global pins (hot loops).
    std::vector<std::pair<int, int>> host_pool;  // (host_reg, borrowed_global or -1)
    if (!PinX8()) host_pool.push_back({11, -1});
    host_pool.push_back({10, -1});
    if (min_free_gpr_needed <= 3) {
        host_pool.push_back({9, -1});
    }
    {
        std::vector<std::pair<int, int>> glob_cands;
        for (const auto& [gg, hh] : kGlobalGprPins) {
            if (gg != 30 && gg != 31) {
                if (any_loop || global_used[gg] == 0) {
                    glob_cands.push_back({hh, gg});
                }
            }
        }
        std::sort(glob_cands.begin(), glob_cands.end(), [&](const auto& a, const auto& b) {
            return global_used[a.second] != global_used[b.second] ? global_used[a.second] < global_used[b.second]
                                                                  : a.second > b.second;
        });
        for (const std::pair<int, int>& gc : glob_cands) {
            host_pool.push_back(gc);
        }
    }
    size_t pi = 0;
    for (int g : gpr_cands) {
        while (pi < host_pool.size()) {
            const auto [host, bglob] = host_pool[pi];
            if (bglob < 0 && host == 9) {
                // Only spend the 3rd volatile reg (r9) on genuinely hot guest GPRs so scratch pressure stays low.
                if (gpr_score[g] < 12 && !(any_loop && gpr_loop_score[g] >= 16)) {
                    ++pi;
                    continue;
                }
            }
            if (bglob >= 0) {
                if (global_used[bglob] == 0) {
                    const int min_unused = has_calls ? (6 + 2 * call_weight_sum) : 5;
                    if (!any_loop && gpr_score[g] < min_unused) {
                        ++pi;
                        continue;
                    }
                    if (any_loop && gpr_score[g] < 4 + 2 * call_weight_sum) {
                        ++pi;
                        continue;
                    }
                } else {
                    // Only borrow a used global pin if candidate is genuinely hot in a loop and beats global pin usage
                    const int min_loop = opts.aggressive_alloc ? 8 : 16;
                    const int borrow_margin = (opts.aggressive_alloc ? 4 : 16) + 4 * call_weight_sum;
                    if (gpr_loop_score[g] < min_loop || gpr_score[g] <= global_used[bglob] + borrow_margin) {
                        ++pi;
                        continue;
                    }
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
            break;
        }
    }

    if (HasLocalPins()) {
        bool all_skip = !has_calls;
        for (const LocalGprPin& p : local_gpr_pins) {
            if (p.borrowed_global >= 0 || !p.skip_entry_load) all_skip = false;
        }
        for (const LocalQPin& p : local_q_pins) {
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
        int free_wt_host = -1;
        for (int cand : {11, 10}) {
            if (cand == 11 && PinX8()) continue;
            if (!(gpr_local_pin_mask & (1u << cand))) {
                free_wt_host = cand;
                break;
            }
        }
        if (free_wt_host >= 0) {
            wt_map_reg = free_wt_host;
            wt_map_borrowed_global = -1;
            gpr_local_pin_mask |= 1u << free_wt_host;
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
        for (const LocalQPin& p : local_q_pins) {
            if (p.borrowed_global >= 0) any_borrow = true;
        }
        use_self_entry = !any_borrow && !opts.preempt_check;
    }

    // 7. Loop-scoped register pinning (CFG live-range splitting) for call-free natural loops.
    const auto build_region = [&](const int (&g_arr)[32], const int (&q_arr)[32]) -> PinRegion {
        PinRegion reg;
        std::copy(std::begin(g_arr), std::end(g_arr), std::begin(reg.gpr_pin));
        std::copy(std::begin(q_arr), std::end(q_arr), std::begin(reg.q_pin));
        std::fill(std::begin(reg.host_gpr_guest), std::end(reg.host_gpr_guest), static_cast<s8>(-1));
        std::fill(std::begin(reg.host_xmm_guest), std::end(reg.host_xmm_guest), static_cast<s8>(-1));
        for (int g = 0; g < 32; ++g) {
            if (reg.gpr_pin[g] >= 0) {
                reg.host_gpr_guest[reg.gpr_pin[g]] = static_cast<s8>(g);
            }
            if (reg.q_pin[g] >= 0) {
                reg.host_xmm_guest[reg.q_pin[g]] = static_cast<s8>(g);
            }
        }
        u32 gmask = 0;
        for (int h : {9, 10, 11}) {
            if (h == wt_map_reg) {
                gmask |= 1u << h;
            } else if (reg.host_gpr_guest[h] >= 0) {
                if (!(h == 11 && PinX8() && reg.host_gpr_guest[11] == 8)) {
                    gmask |= 1u << h;
                }
            }
        }
        reg.gpr_local_pin_mask = gmask;
        u32 xmask = 0;
        for (const XmmGprPin& p : xmm_gpr_pins) {
            xmask |= 1u << p.host_xmm;
        }
        for (int hx = 0; hx < 7; ++hx) {
            if (reg.host_xmm_guest[hx] >= 0) {
                xmask |= 1u << hx;
            }
        }
        reg.xmm_local_pin_mask = xmask;
        bool differs = wt_map_reg >= 0 || !xmm_gpr_pins.empty();
        for (int g = 0; g < 32 && !differs; ++g) {
            if (reg.gpr_pin[g] != GlobalGprHost(g) || reg.q_pin[g] != GlobalQHost(g)) {
                differs = true;
            }
        }
        reg.has_local_pins = differs;
        return reg;
    };

    regions.push_back(build_region(gpr_pin, q_pin));
    if (!any_loop || nb < 3) {
        return;
    }

    std::vector<NxCpu::Aot::Cfg::NaturalLoop> nat_loops;
    std::vector<int> blk_depth;
    NxCpu::Aot::Cfg::FindNaturalLoops(succs, preds, nat_loops, blk_depth);
    if (nat_loops.empty()) {
        return;
    }
    std::sort(nat_loops.begin(), nat_loops.end(),
              [](const NxCpu::Aot::Cfg::NaturalLoop& a, const NxCpu::Aot::Cfg::NaturalLoop& b) {
                  return a.blocks.size() != b.blocks.size() ? a.blocks.size() < b.blocks.size() : a.header < b.header;
              });

    const PinRegion base_reg = regions[0];
    // Per-block scratch pressure and per-guest-reg counts (precomputed once for all blocks in any natural loop).
    std::vector<u8> blk_min_gpr(nb, 3);
    std::vector<u8> blk_min_xmm(nb, 4);
    std::vector<u8> blk_uses_xmm(nb, 0);
    std::vector<u8> blk_has_call_or_bar(nb, 0);
    for (size_t bi = 0; bi < nb; ++bi) {
        if (blk_depth[bi] == 0) continue;
        const BlockRec& b = fn.blocks[bi];
        const BlockKind bk = static_cast<BlockKind>(b.kind);
        if (bk == BlockKind::Call || bk == BlockKind::CallIndirect) {
            blk_has_call_or_bar[bi] = 1;
        }
        u8 mg = 3;
        u8 mx = 4;
        bool ux = false;
        for (u32 k = 0; k < b.num_insts; ++k) {
            const InstRec& i = fn.insts[b.first_inst + k];
            const u16 o = i.opcode;
            if (o == O(Op::CRC32ISO8) || o == O(Op::CRC32ISO16) || o == O(Op::CRC32ISO32) || o == O(Op::CRC32ISO64) ||
                o == O(Op::A64ExclusiveWriteMemory8) || o == O(Op::A64ExclusiveWriteMemory16) ||
                o == O(Op::A64ExclusiveWriteMemory32) || o == O(Op::A64ExclusiveWriteMemory64) ||
                o == O(Op::A64ExclusiveWriteMemory128) || o == O(Op::A64ExclusiveReadMemory128) ||
                ((o == O(Op::Add32) || o == O(Op::Add64) || o == O(Op::Sub32) || o == O(Op::Sub64)) &&
                 i.args[2].kind == 1)) {
                mg = 4;
            }
            if (o == O(Op::VectorTableLookup128) || o == O(Op::VectorTableLookup64) || o == O(Op::VectorReverseBits)) {
                mx = 7;
            } else if (mx < 6 &&
                       (o == O(Op::FPVectorFromSignedFixed32) || o == O(Op::FPVectorFromUnsignedFixed32) ||
                        o == O(Op::VectorArithmeticVShift32) || o == O(Op::VectorLogicalVShift32) ||
                        o == O(Op::SHA256Hash) || o == O(Op::SHA256MessageSchedule0) ||
                        o == O(Op::SHA256MessageSchedule1) ||
                        (!opts.fast_nan &&
                         (o == O(Op::FPMulAdd32) || o == O(Op::FPMulAdd64) ||
                          o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64) ||
                          o == O(Op::FPVectorMulAdd32) || o == O(Op::FPVectorMulAdd64))))) {
                mx = 6;
            } else if (mx < 5 &&
                       (o == O(Op::FPMin32) || o == O(Op::FPMin64) || o == O(Op::FPMax32) || o == O(Op::FPMax64) ||
                        o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) ||
                        o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64) ||
                        o == O(Op::FPVectorMin32) || o == O(Op::FPVectorMin64) ||
                        o == O(Op::FPVectorMax32) || o == O(Op::FPVectorMax64) ||
                        o == O(Op::FPVectorMinNumeric32) || o == O(Op::FPVectorMinNumeric64) ||
                        o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64) ||
                        o == O(Op::FPVectorPairedAdd32) || o == O(Op::FPVectorPairedAdd64) ||
                        o == O(Op::FPVectorPairedAddLower32) ||
                        o == O(Op::FPVectorToSignedFixed32) || o == O(Op::FPVectorToUnsignedFixed32) ||
                        o == O(Op::FPVectorRecipStepFused32) || o == O(Op::FPVectorRecipStepFused64) ||
                        o == O(Op::FPVectorRSqrtStepFused32) || o == O(Op::FPVectorRSqrtStepFused64) ||
                        o == O(Op::FPRecipStepFused32) || o == O(Op::FPRecipStepFused64) ||
                        o == O(Op::FPRSqrtStepFused32) || o == O(Op::FPRSqrtStepFused64) ||
                        o == O(Op::VectorPopulationCount))) {
                mx = 5;
            }
            if (!ux && (GuestQOf(i) >= 0 || (i.type & kU128))) {
                ux = true;
            }
        }
        blk_min_gpr[bi] = mg;
        blk_min_xmm[bi] = mx;
        blk_uses_xmm[bi] = ux ? 1 : 0;
    }

    const auto eval_region_score = [&](const std::vector<size_t>& lblocks, const PinRegion& reg) -> int {
        int saved = 0;
        for (size_t bi : lblocks) {
            const int w = 1 << std::min(3, std::max(0, blk_depth[bi] - 1));
            const BlockRec& b = fn.blocks[bi];
            for (u32 k = 0; k < b.num_insts; ++k) {
                const InstRec& i = fn.insts[b.first_inst + k];
                const int gg = GuestGprOf(i);
                if (gg >= 0 && gg < 32 && gpr_xmm_pin[gg] < 0) {
                    saved += ((reg.gpr_pin[gg] >= 0 ? 1 : 0) - (base_reg.gpr_pin[gg] >= 0 ? 1 : 0)) * w;
                }
                const int qq = GuestQOf(i);
                if (qq >= 0 && qq < 32) {
                    saved += ((reg.q_pin[qq] >= 0 ? 1 : 0) - (base_reg.q_pin[qq] >= 0 ? 1 : 0)) * w;
                }
            }
        }
        return saved;
    };

    const auto build_loop_region = [&](const std::vector<size_t>& lblocks, PinRegion& out_reg, int& out_saved,
                                       int& out_calls) -> bool {
        if (lblocks.empty() || lblocks.size() > 768) return false;
        int n_calls = 0;
        u8 lmin_gpr = spare_scratch ? 4 : 3;
        u8 lmin_xmm = spare_scratch ? 7 : 4;
        bool lhas_xmm = false;
        int lg_score[32] = {};
        int lq_score[32] = {};
        bool lg_wr[32] = {};
        bool lq_wr[32] = {};
        for (size_t bi : lblocks) {
            if (blk_has_call_or_bar[bi]) ++n_calls;
            if (blk_min_gpr[bi] > lmin_gpr) lmin_gpr = blk_min_gpr[bi];
            if (blk_min_xmm[bi] > lmin_xmm) lmin_xmm = blk_min_xmm[bi];
            if (blk_uses_xmm[bi]) lhas_xmm = true;
            const int w = 1 << std::min(3, std::max(0, blk_depth[bi] - 1));
            const BlockRec& b = fn.blocks[bi];
            for (u32 k = 0; k < b.num_insts; ++k) {
                const InstRec& i = fn.insts[b.first_inst + k];
                const int gg = GuestGprOf(i);
                if (gg >= 0 && gg < 32 && gpr_xmm_pin[gg] < 0) {
                    lg_score[gg] += w;
                    if (IsGuestWrite(i)) lg_wr[gg] = true;
                }
                const int qq = GuestQOf(i);
                if (qq >= 0 && qq < 32) {
                    lq_score[qq] += w;
                    if (IsGuestWrite(i)) lq_wr[qq] = true;
                }
            }
        }
        // Reject call-heavy loops (> 25% of blocks are calls); allow call-free and sparse-call loops.
        if (n_calls > 0 && static_cast<size_t>(n_calls) * 4 > lblocks.size()) return false;
        const int eff_calls = n_calls > 0 ? std::min(n_calls, 6) : 0;
        const int min_free_sc = n_calls > 0 ? std::max(3, (eff_calls + 1) / 2) : 2;
        const int min_borrow_sc = n_calls > 0 ? std::max(4, eff_calls) : 2;
        const int borrow_margin = n_calls > 0 ? std::max(5, eff_calls + 2) : 4;

        // GPR assignment: keep base inhabitants where optimal, prefer free volatile regs, then unused/cold globals.
        static constexpr int kAllGprHosts[10] = {10, 11, 9, 13, 8, 3, 5, 6, 7, 12};
        std::vector<int> avail_h;
        avail_h.reserve(10);
        for (int h : kAllGprHosts) {
            if (h == 9 && lmin_gpr > 3) continue;
            if (h == wt_map_reg) continue;
            avail_h.push_back(h);
        }
        std::vector<int> ranked_g;
        for (int g = 0; g < 32; ++g) {
            if (lg_score[g] > 0 && gpr_xmm_pin[g] < 0) ranked_g.push_back(g);
        }
        std::sort(ranked_g.begin(), ranked_g.end(), [&](int a, int b) {
            if (lg_score[a] != lg_score[b]) return lg_score[a] > lg_score[b];
            const bool pa = base_reg.gpr_pin[a] >= 0;
            const bool pb = base_reg.gpr_pin[b] >= 0;
            if (pa != pb) return pa > pb;
            return a < b;
        });

        s8 new_hg[16];
        std::copy(std::begin(base_reg.host_gpr_guest), std::end(base_reg.host_gpr_guest), std::begin(new_hg));
        bool host_locked[16] = {};
        bool guest_done[32] = {};
        const auto is_avail_h = [&](int h) -> bool {
            for (int cand_h : avail_h) {
                if (cand_h == h) return true;
            }
            return false;
        };
        const size_t top_k_g = std::min(ranked_g.size(), avail_h.size());
        for (size_t idx = 0; idx < top_k_g; ++idx) {
            const int g = ranked_g[idx];
            const int base_h = base_reg.gpr_pin[g];
            if (base_h >= 0 && is_avail_h(base_h)) {
                host_locked[base_h] = true;
                guest_done[g] = true;
            }
        }
        for (size_t idx = 0; idx < top_k_g; ++idx) {
            const int g = ranked_g[idx];
            if (guest_done[g]) continue;
            int best_h = -1;
            int best_prio = INT32_MAX;
            for (size_t hi = 0; hi < avail_h.size(); ++hi) {
                const int h = avail_h[hi];
                if (host_locked[h]) continue;
                const int g_old = base_reg.host_gpr_guest[h];
                int prio = INT32_MAX;
                if (g_old < 0) {
                    if (lg_score[g] >= min_free_sc || (n_calls == 0 && !lg_wr[g] && lg_score[g] >= 1)) {
                        prio = static_cast<int>(hi);  // 0..9: free host reg
                    }
                } else if (lg_score[g_old] == 0) {
                    if (lg_score[g] >= min_borrow_sc) {
                        const int base_off = (g_old == 30) ? 10 : (!IsGlobalGpr(g_old) ? 20 : (g_old == 31 ? 40 : 30));
                        prio = base_off + static_cast<int>(hi);
                    }
                } else {
                    if (lg_score[g] >= lg_score[g_old] + borrow_margin) {
                        prio = 100 + lg_score[g_old] * 16 + static_cast<int>(hi);
                    }
                }
                if (prio < best_prio) {
                    best_prio = prio;
                    best_h = h;
                }
            }
            if (best_h >= 0) {
                host_locked[best_h] = true;
                guest_done[g] = true;
                new_hg[best_h] = static_cast<s8>(g);
            }
        }

        // XMM Q assignment (when FP/SIMD is used in the function and loop).
        s8 new_hx[16];
        std::copy(std::begin(base_reg.host_xmm_guest), std::end(base_reg.host_xmm_guest), std::begin(new_hx));
        if (fn_has_xmm && lhas_xmm) {
            std::vector<int> avail_x;
            avail_x.reserve(12);
            static constexpr int kFreeXHosts[3] = {6, 5, 4};
            const int max_fx = std::min(3, std::max(0, 7 - static_cast<int>(lmin_xmm)));
            for (int fi = 0; fi < max_fx; ++fi) avail_x.push_back(kFreeXHosts[fi]);
            static constexpr int kGlobXHosts[9] = {11, 7, 8, 9, 10, 15, 14, 13, 12};
            for (int hx : kGlobXHosts) avail_x.push_back(hx);

            std::vector<int> ranked_q;
            for (int q = 0; q < 32; ++q) {
                if (lq_score[q] > 0) ranked_q.push_back(q);
            }
            std::sort(ranked_q.begin(), ranked_q.end(), [&](int a, int b) {
                if (lq_score[a] != lq_score[b]) return lq_score[a] > lq_score[b];
                const bool pa = base_reg.q_pin[a] >= 0;
                const bool pb = base_reg.q_pin[b] >= 0;
                if (pa != pb) return pa > pb;
                return a < b;
            });

            bool xhost_locked[16] = {};
            bool q_done[32] = {};
            const auto is_avail_x = [&](int hx) -> bool {
                for (int cand_x : avail_x) {
                    if (cand_x == hx) return true;
                }
                return false;
            };
            const size_t top_k_q = std::min(ranked_q.size(), avail_x.size());
            for (size_t idx = 0; idx < top_k_q; ++idx) {
                const int q = ranked_q[idx];
                const int base_hx = base_reg.q_pin[q];
                if (base_hx >= 0 && is_avail_x(base_hx)) {
                    xhost_locked[base_hx] = true;
                    q_done[q] = true;
                }
            }
            for (size_t idx = 0; idx < top_k_q; ++idx) {
                const int q = ranked_q[idx];
                if (q_done[q]) continue;
                int best_hx = -1;
                int best_prio = INT32_MAX;
                for (size_t xi = 0; xi < avail_x.size(); ++xi) {
                    const int hx = avail_x[xi];
                    if (xhost_locked[hx]) continue;
                    const int q_old = base_reg.host_xmm_guest[hx];
                    int prio = INT32_MAX;
                    if (q_old < 0) {
                        if (lq_score[q] >= min_free_sc || (n_calls == 0 && !lq_wr[q] && lq_score[q] >= 1)) {
                            prio = static_cast<int>(xi);
                        }
                    } else if (lq_score[q_old] == 0) {
                        if (lq_score[q] >= min_borrow_sc) {
                            prio = (!IsGlobalQ(q_old) ? 20 : 30) + static_cast<int>(xi);
                        }
                    } else {
                        if (lq_score[q] >= lq_score[q_old] + borrow_margin) {
                            prio = 100 + lq_score[q_old] * 16 + static_cast<int>(xi);
                        }
                    }
                    if (prio < best_prio) {
                        best_prio = prio;
                        best_hx = hx;
                    }
                }
                if (best_hx >= 0) {
                    xhost_locked[best_hx] = true;
                    q_done[q] = true;
                    new_hx[best_hx] = static_cast<s8>(q);
                }
            }
        }

        int cand_gpr[32];
        int cand_q[32];
        std::fill(std::begin(cand_gpr), std::end(cand_gpr), -1);
        std::fill(std::begin(cand_q), std::end(cand_q), -1);
        int changed_hosts = 0;
        for (int h = 0; h < 16; ++h) {
            if (new_hg[h] != base_reg.host_gpr_guest[h]) ++changed_hosts;
            if (new_hg[h] >= 0) cand_gpr[new_hg[h]] = h;
        }
        for (int hx = 0; hx < 16; ++hx) {
            if (new_hx[hx] != base_reg.host_xmm_guest[hx]) ++changed_hosts;
            if (new_hx[hx] >= 0) cand_q[new_hx[hx]] = hx;
        }
        if (changed_hosts == 0) return false;

        int saved = 0;
        for (int g = 0; g < 32; ++g) {
            saved += ((cand_gpr[g] >= 0 ? 1 : 0) - (base_reg.gpr_pin[g] >= 0 ? 1 : 0)) * lg_score[g];
            saved += ((cand_q[g] >= 0 ? 1 : 0) - (base_reg.q_pin[g] >= 0 ? 1 : 0)) * lq_score[g];
        }
        const int min_saved = n_calls > 0 ? std::max(6, eff_calls * 2) : 2;
        if (saved < min_saved) return false;
        out_reg = build_region(cand_gpr, cand_q);
        out_saved = saved;
        out_calls = n_calls;
        return true;
    };

    std::vector<int> reg_saved(1, 0);
    std::vector<int> reg_calls(1, 0);
    std::vector<std::vector<size_t>> reg_blocks(1);
    for (const NxCpu::Aot::Cfg::NaturalLoop& nl : nat_loops) {
        std::vector<int> inner_rids;
        for (size_t bi : nl.blocks) {
            const int r = block_region[bi];
            if (r > 0 && std::find(inner_rids.begin(), inner_rids.end(), r) == inner_rids.end()) {
                inner_rids.push_back(r);
            }
        }
        if (inner_rids.empty()) {
            if (regions.size() >= 64) continue;
            PinRegion cand;
            int saved = 0;
            int ncalls = 0;
            if (!build_loop_region(nl.blocks, cand, saved, ncalls)) continue;
            const int rid = static_cast<int>(regions.size());
            regions.push_back(cand);
            reg_saved.push_back(saved);
            reg_calls.push_back(ncalls);
            reg_blocks.push_back(nl.blocks);
            for (size_t bi : nl.blocks) {
                block_region[bi] = rid;
            }
        } else {
            // Verify every overlapped inner region is strictly contained in nl.blocks before attempting absorption.
            bool all_contained = true;
            for (int irid : inner_rids) {
                for (size_t ibi : reg_blocks[irid]) {
                    if (std::find(nl.blocks.begin(), nl.blocks.end(), ibi) == nl.blocks.end()) {
                        all_contained = false;
                        break;
                    }
                }
                if (!all_contained) break;
            }
            if (!all_contained) continue;
            PinRegion cand;
            int full_saved = 0;
            int full_calls = 0;
            if (!build_loop_region(nl.blocks, cand, full_saved, full_calls)) continue;
            int inner_old_sum = 0;
            int inner_new_sum = 0;
            bool any_inner_cf = false;
            for (int irid : inner_rids) {
                inner_old_sum += reg_saved[irid];
                inner_new_sum += eval_region_score(reg_blocks[irid], cand);
                if (reg_calls[irid] == 0) any_inner_cf = true;
            }
            // Absorb inner loop(s) into outer loop only if inner loops keep >= 90% (100% if outer has calls and inner is call-free)
            // of their savings AND outer adds net gain.
            const bool retain_ok = (full_calls > 0 && any_inner_cf)
                                       ? (inner_new_sum >= inner_old_sum)
                                       : (inner_new_sum * 10 >= inner_old_sum * 9);
            if (retain_ok && full_saved >= inner_old_sum + 2) {
                const int keep_rid = inner_rids[0];
                regions[keep_rid] = cand;
                reg_saved[keep_rid] = full_saved;
                reg_calls[keep_rid] = full_calls;
                reg_blocks[keep_rid] = nl.blocks;
                for (size_t idx = 1; idx < inner_rids.size(); ++idx) {
                    reg_blocks[inner_rids[idx]].clear();
                    reg_saved[inner_rids[idx]] = 0;
                    reg_calls[inner_rids[idx]] = 0;
                }
                for (size_t bi : nl.blocks) {
                    block_region[bi] = keep_rid;
                }
            }
        }
    }

    if (regions.size() <= 1) {
        return;
    }

    // 7b. Cross-region eviction liveness & entry-load safety fixup.
    use_self_entry = false;
    std::vector<u32> blk_evict_gpr(nb, 0);
    std::vector<u32> blk_evict_q(nb, 0);
    for (size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi]) continue;
        const int rA = block_region[bi];
        for (size_t s : succs[bi]) {
            const int rB = block_region[s];
            if (rA == rB) continue;
            for (int h = 0; h < 16; ++h) {
                const int g_old = regions[rA].host_gpr_guest[h];
                if (g_old >= 0 && !IsGlobalGpr(g_old) && regions[rB].host_gpr_guest[h] != g_old) {
                    blk_evict_gpr[bi] |= 1u << g_old;
                }
            }
            for (int hx = 0; hx < 16; ++hx) {
                const int q_old = regions[rA].host_xmm_guest[hx];
                if (q_old >= 0 && !IsGlobalQ(q_old) && regions[rB].host_xmm_guest[hx] != q_old) {
                    blk_evict_q[bi] |= 1u << q_old;
                }
            }
        }
    }
    if (prune) {
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t bi = nb; bi-- > 0;) {
                u32 out = may_def_out[bi] & blk_evict_gpr[bi];
                if (!is_call(bi)) {
                    for (size_t next : succs[bi]) out |= gpr_live_in[next];
                }
                const u32 in = gpr_live_in[bi] | (out & ~blk_def[bi]);
                if (in != gpr_live_in[bi]) {
                    gpr_live_in[bi] = in;
                    changed = true;
                }
                u32 qout = q_may_def_out[bi] & blk_evict_q[bi];
                if (!is_call(bi)) {
                    for (size_t next : succs[bi]) qout |= q_live_in[next];
                }
                const u32 qin = q_live_in[bi] | (qout & ~blk_q_def[bi]);
                if (qin != q_live_in[bi]) {
                    q_live_in[bi] = qin;
                    changed = true;
                }
            }
        }
    }
    u32 partial_evict_gpr = 0;
    u32 partial_evict_q = 0;
    for (size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi] || block_region[bi] != 0) continue;
        partial_evict_gpr |= blk_evict_gpr[bi] & may_def_out[bi] & ~must_def_out[bi];
        partial_evict_q |= blk_evict_q[bi] & q_may_def_out[bi] & ~q_must_def_out[bi];
    }
    for (LocalGprPin& p : local_gpr_pins) {
        if (!p.skip_entry_load) continue;
        if ((prune && ((gpr_live_in[0] >> p.guest) & 1u)) ||
            (!prune && ((partial_evict_gpr >> p.guest) & 1u)) ||
            (opts.preempt_check && ((partial_at_poll >> p.guest) & 1u))) {
            p.skip_entry_load = false;
        }
    }
    for (LocalQPin& p : local_q_pins) {
        if (!p.skip_entry_load) continue;
        if ((prune && ((q_live_in[0] >> p.guest) & 1u)) ||
            (!prune && ((partial_evict_q >> p.guest) & 1u)) ||
            (opts.preempt_check && ((q_partial_at_poll >> p.guest) & 1u))) {
            p.skip_entry_load = false;
        }
    }
    if (HasLocalPins()) {
        bool all_skip = !has_calls && wt_map_reg < 0;
        for (const LocalGprPin& p : local_gpr_pins) {
            if (p.borrowed_global >= 0 || !p.skip_entry_load) all_skip = false;
        }
        for (const LocalQPin& p : local_q_pins) {
            if (p.borrowed_global >= 0 || !p.skip_entry_load) all_skip = false;
        }
        for (const XmmGprPin& p : xmm_gpr_pins) {
            if (!p.skip_entry_lo || (p.g_hi >= 0 && !p.skip_entry_hi)) all_skip = false;
        }
        per_exit_flush = all_skip || prune;
        needs_entry_prologue = !all_skip;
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
