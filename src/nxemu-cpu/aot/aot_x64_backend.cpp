// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Function-level x86-64 AOT codegen driver: block terminals, HLE byte loops,
// prologue/epilogue emission, host trampoline, and public compilation entry points.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

namespace NxCpu::Aot::Internal::X64 {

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
                const int cold_sub = ColdSub();
                c.sub(rsp, cold_sub);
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
                c.add(rsp, cold_sub);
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
            const int cold_sub = ColdSub();
            c.sub(rsp, cold_sub);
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
            c.add(rsp, cold_sub);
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

bool OwnCompiler::HleMemsetEligible() {
    if (host_entry || !opts.hle_mem || has_calls || fn.blocks.empty()) {
        return false;
    }
    // General structural IR signature for pure leaf memset(dst=X0, byte=W1, len=X2) -> X0:
    // 1. Only Jump/Cond/CheckBit/Return blocks; no syscalls/barriers/FP scalar/memory reads; SP, X0, X19..X30 untouched.
    // 2. Unpinned live-in at entry is empty (or X30 only); X0, X1, X2 are read.
    // 3. Contains a loop with bulk 64/128-bit stores (>= 4 wide stores and Sub64 by >= 32).
    if (gpr_live_in.empty() || (gpr_live_in[0] & ~(1u << 30)) != 0) {
        return false;
    }
    bool has_any_loop = false;
    for (bool h : is_loop_header) {
        if (h) has_any_loop = true;
    }
    if (!has_any_loop) return false;

    u32 read_gprs_mask = 0;
    int total_stores_wide = 0;
    bool has_bulk_step = false;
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
                o == O(Op::A64SetSP) || IsFpScalar(o) ||
                o == O(Op::A64ReadMemory8) || o == O(Op::A64ReadMemory16) || o == O(Op::A64ReadMemory32) ||
                o == O(Op::A64ReadMemory64) || o == O(Op::A64ReadMemory128)) {
                return false;
            }
            const int gg_any = GuestGprOf(i);
            if (gg_any >= 0 && gg_any < 31 && !IsGuestWrite(i)) {
                read_gprs_mask |= 1u << gg_any;
            }
            if (IsGuestWrite(i)) {
                const int gg = GuestGprOf(i);
                if (gg == 0 || gg >= 19) return false;
                const int gq = GuestQOf(i);
                if (gq >= 8 && gq < 16) return false;  // AAPCS64 callee-saved Q8..Q15
            }
            if (o == O(Op::A64WriteMemory64) || o == O(Op::A64WriteMemory128)) {
                ++total_stores_wide;
            } else if (o == O(Op::Sub64) && i.args[1].kind == 2 && i.args[1].imm >= 32) {
                has_bulk_step = true;
            }
        }
    }
    if ((read_gprs_mask & 7u) != 7u || !has_bulk_step || total_stores_wide < 4) {
        return false;
    }

    return NxCpu::Aot::IrInterp::BehavesAsMemset<FunctionIR, BlockKind>(fn);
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

void OwnCompiler::EmitHleMemset(Label& generic) {
    // Only scratch registers are modified, and memset is idempotent so replaying
    // from `generic` on a protected/unmapped page fault is always exact.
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
        c.cmp(rsi, 65536);  // bound time until the next cooperative poll
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    // Zero-frame leaf: rbx=X0=dst, rbp=X1=byte, rsi=X2=len, r13=LR, r14=membase.
    Label lt32, lt16, lt8, lt4, gt64, loop128, tail64, tail_final, ret_zero, finish;
    c.test(rsi, rsi);
    c.jz(ret_zero, CodeGenerator::T_NEAR);
    c.lea(rcx, ptr[r14 + rbx]);
    c.vmovd(xmm0, ebp);
    c.vpbroadcastb(ymm0, xmm0);
    c.cmp(rsi, 32);
    c.jb(lt32, CodeGenerator::T_NEAR);
    c.cmp(rsi, 64);
    c.ja(gt64, CodeGenerator::T_NEAR);
    // 32..64 bytes: 2 overlapping 32-byte AVX2 stores
    access(); c.vmovdqu(yword[rcx], ymm0);
    access(); c.vmovdqu(yword[rcx + rsi - 32], ymm0);
    c.jmp(finish, CodeGenerator::T_NEAR);

    // > 64 bytes: 128-byte unrolled loop (2 x zmm or 4 x ymm) + overlapping 64-byte tail
    c.L(gt64);
    static const Xbyak::util::Cpu cpu;
    if (cpu.has(Xbyak::util::Cpu::tAVX512F)) {
        c.vinserti64x4(zmm0, zmm0, ymm0, 1);
    }
    c.mov(r9, rsi);
    c.cmp(r9, 128);
    c.jb(tail64, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop128);
    if (cpu.has(Xbyak::util::Cpu::tAVX512F)) {
        access(); c.vmovdqu64(zword[rcx], zmm0);
        access(); c.vmovdqu64(zword[rcx + 64], zmm0);
    } else {
        access(); c.vmovdqu(yword[rcx], ymm0);
        access(); c.vmovdqu(yword[rcx + 32], ymm0);
        access(); c.vmovdqu(yword[rcx + 64], ymm0);
        access(); c.vmovdqu(yword[rcx + 96], ymm0);
    }
    c.add(rcx, 128);
    c.sub(r9, 128);
    c.cmp(r9, 128);
    c.jae(loop128, CodeGenerator::T_AUTO);
    c.L(tail64);
    c.test(r9, r9);
    c.jz(finish, CodeGenerator::T_AUTO);
    c.cmp(r9, 64);
    c.jbe(tail_final, CodeGenerator::T_AUTO);
    access(); c.vmovdqu(yword[rcx], ymm0);
    access(); c.vmovdqu(yword[rcx + 32], ymm0);
    c.L(tail_final);
    c.lea(rcx, ptr[r14 + rbx]);
    access(); c.vmovdqu(yword[rcx + rsi - 64], ymm0);
    access(); c.vmovdqu(yword[rcx + rsi - 32], ymm0);
    c.jmp(finish, CodeGenerator::T_NEAR);

    // 1..31 bytes
    c.L(lt32);
    c.cmp(rsi, 16);
    c.jb(lt16, CodeGenerator::T_AUTO);
    access(); c.vmovups(xword[rcx], xmm0);
    access(); c.vmovups(xword[rcx + rsi - 16], xmm0);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(lt16);
    c.cmp(rsi, 8);
    c.jb(lt8, CodeGenerator::T_AUTO);
    c.vmovq(rax, xmm0);
    access(); c.mov(qword[rcx], rax);
    access(); c.mov(qword[rcx + rsi - 8], rax);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(lt8);
    c.cmp(rsi, 4);
    c.jb(lt4, CodeGenerator::T_AUTO);
    c.vmovd(eax, xmm0);
    access(); c.mov(dword[rcx], eax);
    access(); c.mov(dword[rcx + rsi - 4], eax);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(lt4);
    c.mov(eax, ebp);
    access(); c.mov(byte[rcx], al);
    c.mov(r9, rsi);
    c.shr(r9, 1);
    access(); c.mov(byte[rcx + r9], al);
    access(); c.mov(byte[rcx + rsi - 1], al);

    // Clear upper YMM/ZMM state and mark GPU write-track pages
    c.L(finish);
    c.vzeroupper();
    if (!opts.hw_write_track) {
        Label loop, cold, back;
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
        c.L(ret_zero);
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
        c.L(ret_zero);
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
    hle_memset = !hle_memcpy && HleMemsetEligible();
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
    if (hle_memcpy || hle_memset) {
        c.align(16);
        c.L(hle_entry);
        const size_t hle_off = c.getSize();
        if (hle_memcpy) {
            EmitHleMemcpy(zero_frame ? labels[0] : fn_entry);
        } else {
            EmitHleMemset(zero_frame ? labels[0] : fn_entry);
        }
        entry_offset = hle_off;
    }
    if (!host_entry && fn.needs_default_fpcr) {
        // Every external entry, including slot/indirect calls, passes this guard.
        // Supports FPCR = 0 and FPCR = FZ (0x01000000); unwind to Dynarmic for any other FPCR bits.
        c.align(16);
        entry_offset = c.getSize();
        c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
        c.jz((hle_memcpy || hle_memset) ? hle_entry : (zero_frame ? labels[0] : fn_entry), CodeGenerator::T_NEAR);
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


}  // namespace NxCpu::Aot::Internal::X64

namespace NxCpu::Aot::Internal {
using namespace X64;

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
        hle_memcpy = oc.hle_memcpy || oc.hle_memset;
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
