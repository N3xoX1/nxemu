// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Function-level x86-64 AOT codegen driver: block terminals, HLE byte loops,
// prologue/epilogue emission, host trampoline, and public compilation entry points.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

#include <span>

namespace NxCpu::Aot::Internal::X64 {

void OwnCompiler::JumpTo(u64 pc, size_t bi) {
    const int t = BlockIndex(pc);
    if (t < 0) {
        Fail("missing block");
        return;
    }
    const bool back = BackEdge(bi, t);
    if (back || t != next_emitted_block[bi]) {
        const Label& l = back ? labels[t] : after_poll[t];
        c.jmp(l, JType(l));
    }
}

const Label& OwnCompiler::EdgeLabel(size_t src_bi, int dst_bi) {
    const int from_r = BlockRegion(src_bi);
    const int to_r = BlockRegion(static_cast<size_t>(dst_bi));
    const Label& target = BackEdge(src_bi, dst_bi) ? labels[dst_bi] : after_poll[dst_bi];
    if (from_r == to_r) {
        return target;
    }
    edge_labels.emplace_back();
    Label& stub = edge_labels.back();
    const u32 dirty_gpr = src_bi < may_def_out.size() ? may_def_out[src_bi] : ~0u;
    const u32 dirty_q = src_bi < q_may_def_out.size() ? q_may_def_out[src_bi] : ~0u;
    deferred.push_back([this, &stub, from_r, to_r, dirty_gpr, dirty_q, &target]() mutable {
        c.L(stub);
        EmitTransition(from_r, to_r, dirty_gpr, dirty_q);
        c.jmp(target, JType(target));
    });
    return stub;
}

void OwnCompiler::EmitEdgeJump(size_t src_bi, int dst_bi) {
    if (dst_bi < 0) {
        Fail("missing block");
        return;
    }
    const int from_r = BlockRegion(src_bi);
    const int to_r = BlockRegion(static_cast<size_t>(dst_bi));
    const bool falls = dst_bi == next_emitted_block[src_bi] && !BackEdge(src_bi, dst_bi);
    if (from_r == to_r) {
        if (!falls) {
            const Label& target = EdgeLabel(src_bi, dst_bi);
            c.jmp(target, JType(target));
        }
        return;
    }
    if (from_r == 0 && falls) {
        const u32 dirty_gpr = src_bi < may_def_out.size() ? may_def_out[src_bi] : ~0u;
        const u32 dirty_q = src_bi < q_may_def_out.size() ? q_may_def_out[src_bi] : ~0u;
        EmitTransition(from_r, to_r, dirty_gpr, dirty_q);
        return;
    }
    const Label& stub = EdgeLabel(src_bi, dst_bi);
    c.jmp(stub, CodeGenerator::T_NEAR);
}

// All call sites have published their dirty pins (or emit a cold mismatch stub for skipped ones).
// On an unexpected return the callee owns the entire guest state, so one cold exit serves the region.
void OwnCompiler::CheckReturn(u64 expected, const Label* mismatch) {
    if (expected <= INT32_MAX) {
        c.cmp(rax, static_cast<u32>(expected));
    } else {
        c.mov(rcx, expected);
        c.cmp(rax, rcx);
    }
    c.jne(mismatch ? *mismatch : return_mismatch, CodeGenerator::T_NEAR);
}

void OwnCompiler::AfterCall(const BlockRec& b, size_t bi, const AotCalleeSummary* callee, SkippedCallFlush skipped) {
    if (!skipped.Empty()) {
        edge_labels.emplace_back();
        Label& site_mismatch = edge_labels.back();
        CheckReturn(GuestPc(b.end_pc), &site_mismatch);
        deferred.push_back([this, &site_mismatch, sk = std::move(skipped)]() mutable {
            c.L(site_mismatch);
            EmitSkippedCallFlush(sk);
            c.jmp(return_mismatch, CodeGenerator::T_NEAR);
        });
    } else {
        CheckReturn(GuestPc(b.end_pc));
    }
    const int successor = block_of_pc_index[bi * 2];
    if (!host_entry && successor >= 0) {
        const BlockRec& next = fn.blocks[successor];
        if (!next.num_insts && next.kind == static_cast<u32>(BlockKind::TailCall) &&
            next.pc == b.end_pc && next.call_target == GuestPc(next.pc)) {
            // Callers already flushed their pins. Transfer directly using
            // the callee's post-return state, including global guest pins.
            c.mov(rax, qword[rip + kSlotDispPlaceholder]);
            RecordSlotReloc(next.call_slot);
            tail_patches.push_back(c.getSize());
            c.jmp(tail_epi, CodeGenerator::T_NEAR);
            return;
        }
    }
    const int cur_r = BlockRegion(bi);
    const int succ_r = successor >= 0 ? BlockRegion(static_cast<size_t>(successor)) : 0;
    if (RegionHasLocalPins(succ_r)) {
        ReloadRegionFromGlobalAbi(succ_r,
                                  successor >= 0 ? gpr_live_in[successor] : ~0u,
                                  successor >= 0 ? q_live_in[successor] : ~0u,
                                  cur_r == succ_r ? callee : nullptr,
                                  cur_r == succ_r && callee != nullptr);
    }
    JumpTo(b.succ[0], bi);
}

// One acquire load (ordinary MOV on x86) gives a coherent immutable PC/host pair. An empty bucket
// holds a target no guest PC of that bucket can match, so the first test needs no null check.
// A collision or concurrent invalidation always has a slow path.
static void EmitTargetProbe(CodeGenerator& c, Reg64 pc, Reg64 descriptor, Reg64 index, Label& miss,
                            std::vector<std::function<void()>>* cold = nullptr) {
    constexpr u32 mask = static_cast<u32>((AotDispatchTable::kFastCount - 1) << 2);
    static_assert(sizeof(std::atomic<const AotDispatchTable::Target*>) == 8);
    c.mov(descriptor, qword[r15 + offsetof(AotGuestState, fast_table)]);
    c.mov(index.cvt32(), pc.cvt32());
    c.and_(index.cvt32(), mask);
    c.mov(descriptor, qword[descriptor + index * 2]);
    Label check, hit;
    c.L(check);
    c.cmp(qword[descriptor + offsetof(AotDispatchTable::Target, pc)], pc);
    // Acquire on x86. Walk the same chain as AotDispatchTable::Find
    // without saving pins or leaving the current native call stack.
    const auto walk = [&c, descriptor, &miss](Label& retry) {
        c.mov(descriptor, qword[descriptor + offsetof(AotDispatchTable::Target, next)]);
        c.test(descriptor, descriptor);
        c.jnz(retry, CodeGenerator::T_NEAR);
        c.jmp(miss, CodeGenerator::T_NEAR);
    };
    if (cold) {
        Label collision;
        c.jne(collision, CodeGenerator::T_NEAR);
        cold->push_back([&c, collision, check, walk]() mutable {
            c.L(collision);
            walk(check);
        });
        return;
    }
    c.je(hit);
    walk(check);
    c.L(hit);
}

// The function that the slot of an indirect call or jump holds is nearly always the right one. A target
// taken out of the dispatch table no longer matches, so an old slot is harmless. Leaves the target in rax.
void OwnCompiler::EmitTargetCell(u32 slot) {
    using Target = AotDispatchTable::Target;
    static_assert(sizeof(std::atomic<uint64_t>) == 8);
    if (slot == ~0u) {
        EmitTargetProbe(c, rdx, rax, rcx, indirect_miss, &deferred);
        return;
    }
    Label other, found;
    c.mov(rax, qword[rip + kSlotDispPlaceholder]);
    RecordSlotReloc(slot, 0);
    c.cmp(qword[rax + offsetof(Target, live_pc)], rdx);
    c.jne(other, CodeGenerator::T_NEAR);
    c.L(found);
    deferred.push_back([this, slot, other, found]() mutable {
        c.L(other);
        EmitTargetProbe(c, rdx, rax, rcx, indirect_miss);
        c.mov(rcx, qword[rip + kSlotDispPlaceholder]);
        RecordSlotReloc(slot, 0);
        // Written only when empty or out of date: cores share it
        c.cmp(qword[rcx + offsetof(Target, live_pc)], static_cast<u32>(AotDispatchTable::kNoPc));
        c.jne(found, CodeGenerator::T_NEAR);
        c.mov(qword[rip + kSlotDispPlaceholder], rax);
        RecordSlotReloc(slot, 0);
        c.jmp(found, CodeGenerator::T_NEAR);
    });
}

// Only back edges are polled: every loop has one, and to enter a loop costs nothing. The latch polls before
// the operation that decides its branch, and jumps past the poll of the header: one branch per iteration.
// When interrupted, a copy of the end of the block runs instead, saves the flags that only the exit needs
// and enters the header by its own poll. Returns the successor polled this way, -1 if none.
int OwnCompiler::LoopPollEdge(size_t bi) const {
    for (int s = 0; s < 2; ++s) {
        const int t = block_of_pc_index[bi * 2 + s];
        if (back_edge[bi * 2 + s] && BlockRegion(bi) == BlockRegion(static_cast<size_t>(t))) return s;
    }
    return -1;
}

bool OwnCompiler::BackEdge(size_t src_bi, int dst_bi) const {
    for (int s = 0; s < 2; ++s) {
        if (block_of_pc_index[src_bi * 2 + s] == dst_bi) return back_edge[src_bi * 2 + s];
    }
    return true;  // a jump table: not known
}

void OwnCompiler::BeginLoopPoll() {
    loop_poll_open = true;
    loop_poll_cold.emplace();
    CompareHalt(c);
    c.jb(*loop_poll_cold, CodeGenerator::T_NEAR);
    loop_poll_begin = c.getSize();
    loop_poll_deferred = deferred.size();
    loop_poll_traps = trap_records.size();
}

// `end`: where the branch of the latch starts (cc: to the loop, else to `exit`); settle: writes the state owed
void OwnCompiler::EndLoopPoll(size_t end, int loop, CC cc, const Label* exit, std::function<void()> settle) {
    loop_poll_open = false;
    // No label or access to guest memory: the bytes can move, but for the addresses relative to RIP
    if (deferred.size() != loop_poll_deferred || trap_records.size() != loop_poll_traps) {
        Fail("loop poll over a cold path or an access");
        return;
    }
    std::vector<NxCpu::Aot::Fault::Site> floats;
    std::copy_if(float_records.begin(), float_records.end(), std::back_inserter(floats),
                 [&](const NxCpu::Aot::Fault::Site& s) { return s.host_offset >= loop_poll_begin && s.host_offset < end; });
    deferred.push_back([=, this, cold = *loop_poll_cold, begin = loop_poll_begin,
                        constants = std::exchange(poll_constants, {}), settle = std::move(settle), out = exit ? *exit : Label()]() mutable {
        c.L(cold);
        for (NxCpu::Aot::Fault::Site site : floats) {
            site.host_offset += static_cast<u32>(c.getSize() - begin);
            site.resume_offset += static_cast<u32>(c.getSize() - begin);
            float_records.push_back(site);
        }
        size_t at = begin;
        const auto copy = [&](size_t to) {
            while (at < to) c.db(buf_ptr[at++]);
        };
        for (const PollConstant& constant : constants) {
            copy(constant.begin);
            constant.emit();
            at = constant.end;
        }
        copy(end);
        if (exit) Jcc(CC(cc ^ 1), out);
        settle();
        c.jmp(labels[loop], JType(labels[loop]));
    });
}

// Ends block bi with a branch to its first successor on cc, else to the second. The edge s owes the host
// flags of `src` to its successor if live[s].
void OwnCompiler::EmitBranch(size_t bi, CC cc, Src src, const bool (&live)[2], const bool (&arm)[2], bool save) {
    const int t[2] = {block_of_pc_index[bi * 2], block_of_pc_index[bi * 2 + 1]};
    const bool sub = src == Src::Sub, logic = src == Src::Logic;
    const std::shared_ptr<EdgeWrites> writes = CaptureEdgeWrites(bi);
    const auto settle = [=, this, flags = std::array{live[0], live[1]}, form = std::array{arm[0], arm[1]}](int s, bool poll) {
        std::function<void()> pack;
        if (poll ? save : flags[s]) pack = [&] { PackFlags(nullptr, sub, logic, true, form[s]); };
        EmitEdgeWrites(writes.get(), s, poll, pack);
    };
    const auto owes = [&](int s) { return live[s] || (writes && writes->Needs(s)); };
    const auto falls = [&](int s) {
        return t[s] == next_emitted_block[bi] && !back_edge[bi * 2 + s] &&
               BlockRegion(bi) == BlockRegion(static_cast<size_t>(t[s]));
    };
    if (const int loop = LoopPollEdge(bi); loop >= 0) {
        const CC to_loop = loop ? CC(cc ^ 1) : cc;
        Label exit;
        const size_t end = c.getSize();
        const Label& again = after_poll[t[loop]];
        if (owes(loop)) {
            Jcc(CC(to_loop ^ 1), exit);
            settle(loop, false);
            c.jmp(again, JType(again));
        } else {
            Jcc(to_loop, again);
        }
        c.L(exit);
        EndLoopPoll(end, t[loop], to_loop, &exit, [settle, loop] { settle(loop, true); });
        settle(loop ^ 1, false);
        EmitEdgeJump(bi, t[loop ^ 1]);
    } else if (cc == kAlways) {
        settle(0, false);
        EmitEdgeJump(bi, t[0]);
    } else if (owes(0) && !owes(1) && falls(1)) {
        Label edge;
        Jcc(cc, edge);
        const Label& target = EdgeLabel(bi, t[0]);
        deferred.push_back([this, edge, &target, settle]() mutable {
            c.L(edge);
            settle(0, false);
            c.jmp(target, JType(target));
        });
    } else {
        // What the way that branches owes is written out of line
        const int stay = owes(0) != owes(1) ? (owes(0) ? 0 : 1) : falls(0) ? 0 : 1;
        const Label& other = EdgeLabel(bi, t[stay ^ 1]);
        const CC away = stay ? cc : CC(cc ^ 1);
        if (owes(stay ^ 1)) {
            Label edge;
            Jcc(away, edge);
            deferred.push_back([this, edge, &other, settle, stay]() mutable {
                c.L(edge);
                settle(stay ^ 1, false);
                c.jmp(other, JType(other));
            });
        } else {
            Jcc(away, other);
        }
        settle(stay, false);
        EmitEdgeJump(bi, t[stay]);
    }
}

// Compares, and leaves the block if the condition fails
void OwnCompiler::EmitBranchStep(size_t bi, const BranchStep& step) {
    const CC cc = CompareFor(step.op, step.at, step.cond);
    FreeScratch();
    locked_gpr = locked_xmm = 0;
    if (cc == kAlways) return;
    const int s = ConditionHolds(fn.blocks[bi].cond, step.failed) ? 0 : 1, t = block_of_pc_index[bi * 2 + s];
    const std::shared_ptr<EdgeWrites> writes = CaptureEdgeWrites(bi, step.failed);
    const CC away = cc == kNever ? kAlways : CC(cc ^ 1);
    if (LoopPollEdge(bi) == s) {
        Label edge;
        Jcc(away, edge);
        deferred.push_back([this, edge, writes, s, t]() mutable {
            c.L(edge);
            if (writes && writes->Needs(s)) EmitEdgeWrites(writes.get(), s, false, {});
            CompareHalt(c);
            c.jae(after_poll[t], JType(after_poll[t]));
            EmitEdgeWrites(writes.get(), s, true, {});
            c.jmp(labels[t], JType(labels[t]));
        });
    } else if (writes && writes->Needs(s)) {
        Label edge;
        Jcc(away, edge);
        const Label& target = EdgeLabel(bi, t);
        deferred.push_back([this, edge, &target, writes, s]() mutable {
            c.L(edge);
            EmitEdgeWrites(writes.get(), s, false, {});
            c.jmp(target, JType(target));
        });
    } else {
        Jcc(away, EdgeLabel(bi, t));
    }
}

void OwnCompiler::Terminal(size_t bi) {
    const BlockRec& b = fn.blocks[bi];
    const int cur_r = BlockRegion(bi);
    locked_gpr = locked_xmm = 0;
    const auto target = [&]() -> Reg64 {
        const InstRec& t = I(b.term_value);
        return ArgGpr(t, 0);
    };
    switch (static_cast<BlockKind>(b.kind)) {
    case BlockKind::Jump: {
        const int t0 = BlockIndex(b.succ[0]);
        if (t0 < 0 || LoopPollEdge(bi) < 0) {
            EmitEdgeJump(bi, t0);
            break;
        }
        if (sink_jump_nzcv) {
            const Src s = SrcOf(I(static_cast<u32>(sink_jump_op)));
            const std::shared_ptr<EdgeWrites> writes = CaptureEdgeWrites(bi);
            EndLoopPoll(c.getSize(), t0, kAlways, nullptr, [this, writes, s, arm = sink_arm0] {
                EmitEdgeWrites(writes.get(), 0, true, [&] { PackFlags(nullptr, s == Src::Sub, s == Src::Logic, true, arm); });
            });
        } else if (const std::shared_ptr<EdgeWrites> writes = CaptureEdgeWrites(bi)) {
            Label poll;
            CompareHalt(c);
            c.jb(poll, CodeGenerator::T_NEAR);
            deferred.push_back([this, poll, writes, t0]() mutable {
                c.L(poll);
                EmitEdgeWrites(writes.get(), 0, true, {});
                c.jmp(labels[t0], JType(labels[t0]));
            });
        } else {
            CompareHalt(c);
            c.jb(labels[t0], JType(labels[t0]));
        }
        if (t0 != next_emitted_block[bi]) c.jmp(after_poll[t0], JType(after_poll[t0]));
        break;
    }
    case BlockKind::Cond: {
        if (BlockIndex(b.succ[0]) < 0 || BlockIndex(b.succ[1]) < 0) {
            Fail("missing block");
            return;
        }
        CC cc;
        if (term_flags_live) {
            // Host RFLAGS are already live from the inplace Add/Sub at the end of the block!
            cc = FusedCC(SrcOf(I(static_cast<u32>(fuse_term_src))), b.cond);
        } else {
            const bool f = fuse_term_src >= 0;
            if (!f && b.cond < 14 && nzcv_src.back() < 0) NeedArmFlags();
            for (const BranchStep& step : branch_steps) EmitBranchStep(bi, step);
            term_places_live = false;
            if (LoopPollEdge(bi) >= 0) BeginLoopPoll();
            cc = f ? CompareFor(fuse_term_op, static_cast<u32>(fuse_term_src), b.cond) : PackedCond(b.cond, nzcv_src.back());
        }
        const Src s = sink_term_nzcv ? SrcOf(I(static_cast<u32>(fuse_term_src))) : Src::None;
        bool live[2] = {sink_live0, sink_live1}, save = sink_term_nzcv;
        const bool arm[2] = {sink_arm0, sink_arm1};
        const int loop = LoopPollEdge(bi);
        if ((live[0] && live[1]) || (loop >= 0 && live[loop])) {
            // Save NZCV once. The ARM layout destroys RFLAGS, so keep the condition in cl
            const bool keep = (arm[0] || arm[1]) && cc < kAlways;
            if (keep) Setcc(cc, cl);
            PackFlags(nullptr, s == Src::Sub, s == Src::Logic, true, arm[0] || arm[1]);
            if (keep) {
                c.test(cl, cl);
                cc = kNE;
            }
            live[0] = live[1] = save = false;
        }
        EmitBranch(bi, cc, s, live, arm, save);
        break;
    }
    case BlockKind::CheckBit: {
        if (BlockIndex(b.succ[0]) < 0 || BlockIndex(b.succ[1]) < 0) {
            Fail("missing block");
            return;
        }
        if (LoopPollEdge(bi) >= 0) BeginLoopPoll();
        CC cc = kNE;
        if (checkbit_fused >= 0) {
            const InstRec& ci = I(static_cast<u32>(checkbit_fused));
            const u16 co = ci.opcode;
            const bool zero = co == O(Op::IsZero32) || co == O(Op::IsZero64);
            const u8 bit = zero ? u8{0} : static_cast<u8>(Imm(ci, 1) & 63);
            cc = zero ? kE : kNE;
            if (checkbit_diff >= 0) {
                const InstRec& di = I(static_cast<u32>(checkbit_diff));
                const bool wide = co == O(Op::IsZero64);
                const Reg64 x = ArgGpr(di, 0);
                if (FitsImm32(di, 1, wide)) {
                    wide ? c.cmp(x, static_cast<u32>(Imm(di, 1))) : c.cmp(x.cvt32(), static_cast<u32>(Imm(di, 1)));
                } else {
                    const Reg64 y = ArgGpr(di, 1);
                    wide ? c.cmp(x, y) : c.cmp(x.cvt32(), y.cvt32());
                }
            } else if (IsImm(ci, 0)) {
                const u64 val = Imm(ci, 0);
                const bool taken = co == O(Op::IsZero32) ? static_cast<u32>(val) == 0 : zero ? val == 0 : (val >> bit & 1) != 0;
                cc = taken ? kAlways : kNever;
            } else if (checkbit_mem_gpr >= 0) {
                const int off = GprOffset(checkbit_mem_gpr);
                if (zero) {
                    checkbit_mem_wide ? c.cmp(qword[r15 + off], 0) : c.cmp(dword[r15 + off], 0);
                } else {
                    c.test(dword[r15 + off + bit / 32 * 4], 1u << bit % 32);
                }
            } else {
                const Reg64 x = (checkbit_src_ref != ~0u) ? ValGpr(checkbit_src_ref) : ArgGpr(ci, 0);
                if (zero) {
                    co == O(Op::IsZero64) ? c.test(x, x) : c.test(x.cvt32(), x.cvt32());
                } else if (bit < 32) {
                    c.test(x.cvt32(), 1u << bit);
                } else {
                    c.bt(x, bit);
                    cc = kB;
                }
            }
        } else if (const InstRec& tv = I(b.term_value); IsImm(tv, 0)) {
            cc = Imm(tv, 0) != 0 ? kAlways : kNever;
        } else {
            const Reg64 v = target();
            c.test(v.cvt32(), v.cvt32());
        }
        EmitBranch(bi, cc, Src::None, {false, false}, {false, false}, false);
        break;
    }
    case BlockKind::Call: {
        const int successor = block_of_pc_index[bi * 2];
        const bool direct_tail_next = !host_entry && successor >= 0 && !fn.blocks[successor].num_insts &&
                                      fn.blocks[successor].kind == static_cast<u32>(BlockKind::TailCall) &&
                                      fn.blocks[successor].pc == b.end_pc &&
                                      fn.blocks[successor].call_target == GuestPc(fn.blocks[successor].pc);
        const int succ_r = successor >= 0 ? BlockRegion(static_cast<size_t>(successor)) : 0;
        const AotCalleeSummary* callee_ptr = (!direct_tail_next && cur_r == succ_r) ? QueryCalleeSummary(b.call_target) : nullptr;
        SkippedCallFlush skipped;
        if (RegionHasLocalPins(cur_r)) {
            u32 mask = may_def_out[bi];
            u32 q_mask = q_may_def_out[bi];
            if (opts.aapcs_abi) {
                mask &= ~kCallDeadGprs;
                q_mask &= ~kCallDeadQs;
            }
            FlushRegionToGlobalAbi(cur_r, mask, q_mask, callee_ptr, callee_ptr ? &skipped : nullptr);
        }
        c.mov(rax, qword[rip + kSlotDispPlaceholder]);
        RecordSlotReloc(b.call_slot, 0);
        c.call(rax);
        ++call_sites;
        AfterCall(b, bi, callee_ptr, std::move(skipped));
        break;
    }
    case BlockKind::TailCall: {
        if (RegionHasLocalPins(cur_r)) {
            FlushRegionToGlobalAbi(cur_r, may_def_out[bi], q_may_def_out[bi]);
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
        needs_indirect_miss = true;
        const Reg64 t = target();
        if (t.getIdx() != rdx.getIdx()) {
            c.mov(rdx, t);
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
                EmitTargetProbe(c, rdx, rax, rcx, indirect_miss);
                c.mov(rax, qword[rax + offsetof(AotDispatchTable::Target, fast_host)]);
                c.call(rax);
                ReloadLocalPins(succ_bi >= 0 ? gpr_live_in[succ_bi] : ~0u,
                                succ_bi >= 0 ? q_live_in[succ_bi] : ~0u);
                c.jmp(after_self, CodeGenerator::T_NEAR);
            });
            CheckReturn(GuestPc(b.end_pc));
            JumpTo(b.succ[0], bi);
            break;
        }
        // Hot path inline: compact 2 MiB hash-table probe -> direct call without jumping to cold tail.
        if (RegionHasLocalPins(cur_r)) {
            FlushRegionToGlobalAbi(cur_r,
                                   (cur_r > 0 || CallLiveness()) ? may_def_out[bi] : ~0u,
                                   (cur_r > 0 || CallLiveness()) ? q_may_def_out[bi] : ~0u);
        }
        EmitTargetCell(b.call_slot);
        c.mov(rax, qword[rax + offsetof(AotDispatchTable::Target, fast_host)]);
        c.call(rax);
        ++call_sites;
        AfterCall(b, bi);
        break;
    }
    case BlockKind::Return: {
        const Reg64 t = target();
        if (t.getIdx() != rax.getIdx()) {
            c.mov(rax, t);
        }
        const bool inline_small_epi = !host_entry && wt_map_borrowed_global < 0 &&
                                      (local_gpr_pins.size() + local_q_pins.size() + xmm_gpr_pins.size() <= 2);
        if (!host_entry && (cur_r > 0 || !HasLocalPins() || per_exit_flush || inline_small_epi)) {
            if (RegionHasLocalPins(cur_r)) {
                u32 mask = may_def_out[bi];
                u32 q_mask = q_may_def_out[bi];
                if (opts.aapcs_abi) {
                    mask &= ~kReturnDeadGprs;
                    q_mask &= ~kReturnDeadQs;
                }
                FlushRegionToGlobalAbi(cur_r, mask, q_mask);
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
        if (std::map<u64, std::vector<u64>>::const_iterator it = fn.indirect_targets.find(b.end_pc); it != fn.indirect_targets.end() && !it->second.empty()) {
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
                        const Label& dst_lbl = EdgeLabel(bi, dst_bi);
                        c.je(dst_lbl, CodeGenerator::T_NEAR);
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
                    std::vector<const Label*> slot_lbl(static_cast<size_t>(nslots), nullptr);
                    for (const auto& [tgt, dst_bi] : entries) {
                        slot_lbl[static_cast<size_t>((tgt - min_pc) >> 2)] = &EdgeLabel(bi, dst_bi);
                    }
                    jump_tables.push_back([this, jtab, fallback, slot_lbl = std::move(slot_lbl)]() mutable {
                        c.align(4);
                        const size_t table_off = c.getSize();
                        c.L(jtab);
                        const size_t fb_off = static_cast<size_t>(fallback.getAddress() - buf_ptr);
                        for (const Label* lbl : slot_lbl) {
                            if (lbl && !lbl->getAddress()) Fail("jump table before its target");
                            const size_t dst_off = lbl ? static_cast<size_t>(lbl->getAddress() - buf_ptr) : fb_off;
                            const s32 rel = static_cast<s32>(static_cast<int64_t>(dst_off) - static_cast<int64_t>(table_off));
                            c.dd(static_cast<u32>(rel));
                        }
                    });
                } else {
                    // Sparse targets: O(log N) binary-search dispatch tree.
                    std::vector<const Label*> entry_lbl;
                    entry_lbl.reserve(nent);
                    for (const auto& [tgt, dst_bi] : entries) {
                        entry_lbl.push_back(&EdgeLabel(bi, dst_bi));
                    }
                    Label fallback;
                    std::function<void(size_t, size_t)> emit_tree = [&](size_t lo, size_t hi) {
                        const size_t cnt = hi - lo;
                        if (cnt <= 3) {
                            for (size_t k = lo; k < hi; ++k) {
                                emit_cmp(entries[k].first);
                                c.je(*entry_lbl[k], CodeGenerator::T_NEAR);
                            }
                            c.jmp(fallback, CodeGenerator::T_NEAR);
                            return;
                        }
                        const size_t mid = lo + cnt / 2;
                        Label left;
                        emit_cmp(entries[mid].first);
                        c.je(*entry_lbl[mid], CodeGenerator::T_NEAR);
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
            if (RegionHasLocalPins(cur_r)) FlushRegionToGlobalAbi(cur_r, may_def_out[bi], q_may_def_out[bi]);
            needs_indirect_miss = true;
            const bool bounded = !opts.run_until_exit || !opts.preempt_check;
            if (bounded) {
                c.cmp(dword[r15 + offsetof(AotGuestState, chain_left)], 1);
                c.jbe(indirect_miss, CodeGenerator::T_NEAR);
            }
            // The target polls the stop flag at its entry, unless it is a finite leaf
            EmitTargetCell(b.call_slot);
            if (bounded) c.dec(dword[r15 + offsetof(AotGuestState, chain_left)]);
            c.mov(rax, qword[rax + offsetof(AotDispatchTable::Target, fast_host)]);
            tail_patches.push_back(c.getSize());
            c.jmp(tail_epi, CodeGenerator::T_NEAR);
            break;
        }
        c.mov(qword[r15 + kStPC], target_in_rdx ? rdx : t);
        SetExit(AotExitIndirect);
        c.xor_(eax, eax);
        if (cur_r > 0 || per_exit_flush) {
            if (RegionHasLocalPins(cur_r)) {
                FlushRegionToGlobalAbi(cur_r,
                                       (cur_r > 0 || CallLiveness()) ? may_def_out[bi] : must_def_out[bi],
                                       (cur_r > 0 || CallLiveness()) ? q_may_def_out[bi] : q_must_def_out[bi]);
            }
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        break;
    }
    default: {
        // Back to the dispatcher after the block (MSR FPCR, IC IVAU): its body has run here.
        // A branch to address 0 goes on there instead.
        if (b.exit_to_zero) {
            c.xor_(eax, eax);
        } else {
            c.mov(rax, GuestPc(b.end_pc));
        }
        c.mov(qword[r15 + kStPC], rax);
        SetExit(AotExitUnsupported);
        c.xor_(eax, eax);
        if (cur_r > 0 || per_exit_flush) {
            if (RegionHasLocalPins(cur_r)) {
                FlushRegionToGlobalAbi(cur_r,
                                       (cur_r > 0 || CallLiveness()) ? may_def_out[bi] : must_def_out[bi],
                                       (cur_r > 0 || CallLiveness()) ? q_may_def_out[bi] : q_must_def_out[bi]);
            }
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        break;
    }
    }
    FreeScratch();
}

bool OwnCompiler::HleMemcpyEligible(bool& out_is_memmove) {
    out_is_memmove = false;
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
    u32 stored_qs = 0;
    u32 load_written_qs = 0;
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
        const BlockKind bk = static_cast<BlockKind>(b.kind);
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
                o == O(Op::Mul32) || o == O(Op::Mul64)) {
                return false;
            }
            const int gg_any = GuestGprOf(i);
            if (gg_any >= 0 && gg_any < 31 && !IsGuestWrite(i)) {
                read_gprs_mask |= 1u << gg_any;
            }
            if (IsGuestWrite(i)) {
                const int gg = GuestGprOf(i);
                if (gg == 0 || gg >= 19) return false;  // X0 return value & callee-saved must stay untouched
                const int gq = GuestQOf(i);
                if (gq >= 8 && gq < 16) return false;  // AAPCS64 callee-saved Q8..Q15
                if (gg >= 0 || gq >= 0) {
                    const int va = o == O(Op::A64SetSP) ? 0 : 1;
                    if (i.args[va].kind == 1 && i.args[va].ref >= b.first_inst && i.args[va].ref < b.first_inst + b.num_insts) {
                        u32 sref = i.args[va].ref;
                        for (int hop = 0; hop < 3; ++hop) {
                            const InstRec& src_inst = fn.insts[sref];
                            const u16 so = src_inst.opcode;
                            if (so == O(Op::ZeroExtendLongToQuad) || so == O(Op::ZeroExtendWordToLong) ||
                                so == O(Op::LeastSignificantWord) || so == O(Op::LeastSignificantHalf) ||
                                so == O(Op::LeastSignificantByte)) {
                                if (src_inst.args[0].kind == 1 && src_inst.args[0].ref >= b.first_inst &&
                                    src_inst.args[0].ref < b.first_inst + b.num_insts) {
                                    sref = src_inst.args[0].ref;
                                    continue;
                                }
                            }
                            break;
                        }
                        if (is_read_op(fn.insts[sref].opcode)) {
                            if (gg >= 0) load_written_gprs |= 1u << gg;
                            if (gq >= 0) load_written_qs |= 1u << gq;
                        }
                    }
                }
            }
            if (is_read_op(o)) {
                if (o == O(Op::A64ReadMemory64)) ++total_loads64;
                else if (o == O(Op::A64ReadMemory128)) total_loads64 += 2;
            } else if (is_write_op(o)) {
                if (o == O(Op::A64WriteMemory64)) ++total_stores64;
                else if (o == O(Op::A64WriteMemory128)) total_stores64 += 2;
                if (i.args[2].kind != 1 || i.args[2].ref < b.first_inst || i.args[2].ref >= b.first_inst + b.num_insts) {
                    return false;
                }
                u32 vref = i.args[2].ref;
                for (int hop = 0; hop < 3; ++hop) {
                    const InstRec& vi = fn.insts[vref];
                    const u16 vo = vi.opcode;
                    if (vo == O(Op::LeastSignificantByte) || vo == O(Op::LeastSignificantHalf) ||
                        vo == O(Op::LeastSignificantWord) || vo == O(Op::ZeroExtendByteToWord) ||
                        vo == O(Op::ZeroExtendHalfToWord) || vo == O(Op::ZeroExtendWordToLong) ||
                        vo == O(Op::ZeroExtendLongToQuad) || vo == O(Op::VectorGetElement64) ||
                        vo == O(Op::VectorGetElement32)) {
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
                } else if (vi.opcode == O(Op::A64GetQ) || vi.opcode == O(Op::A64GetD) || vi.opcode == O(Op::A64GetS)) {
                    const int gq = GuestQOf(vi);
                    if (gq < 0 || gq >= 32) return false;
                    stored_qs |= 1u << gq;
                } else {
                    return false;
                }
            } else if ((o == O(Op::Sub64) || o == O(Op::Add64)) && i.args[1].kind == 2 &&
                       i.args[1].imm >= 32 && i.args[1].imm <= 256) {
                has_bulk_step = true;
            }
        }
    }
    if ((read_gprs_mask & 7u) != 7u || !has_bulk_step || total_loads64 < 8 || total_stores64 < 8 ||
        (stored_gprs & ~load_written_gprs) != 0 || (stored_qs & ~load_written_qs) != 0) {
        return false;
    }

    // The structure only says "copy loop": run the IR on test copies to know it is memcpy/memmove
    return NxCpu::Aot::IrInterp::BehavesAsMemcpy<FunctionIR, BlockKind>(fn, &out_is_memmove);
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
        const BlockKind bk = static_cast<BlockKind>(b.kind);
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
            } else if ((o == O(Op::Sub64) || o == O(Op::Add64)) && i.args[1].kind == 2 &&
                       i.args[1].imm >= 32 && i.args[1].imm <= 256) {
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
    const size_t first = trap_records.size();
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

void OwnCompiler::RecordHleAccess(const Label& generic) {
    if (!opts.fastmem_traps) return;
    NxCpu::Aot::Fault::Site site{};
    site.kind = NxCpu::Aot::Fault::RetryCopy;
    site.host_offset = static_cast<u32>(c.getSize());
    site.resume_offset = static_cast<u32>(generic.getAddress() - buf_ptr);
    trap_records.push_back(site);
    ++trap_sites;
}

// The callback finishes the whole block, so every access of the copy leads to one fault at most.
// The registers it needs (rbx, rbp, rsi) stay intact through the native routine.
void OwnCompiler::RecordHleBlock(NxCpu::Aot::Fault::Kind kind, const Label& generic) {
    if (!opts.fastmem_traps) return;
    RecordHleAccess(generic);
    trap_records.back().kind = kind;
    trap_records.back().id = NxCpu::Aot::Fault::kSiteHle;
}

// After a few of those faults: test the first and last page of each side before the first access
void OwnCompiler::EmitHleHeldTest(NxCpu::Aot::Fault::Kind kind, const Label& generic) {
    if (!WantsCheck(NxCpu::Aot::Fault::kSiteHle)) return;
    Label held, clear;
    const auto test = [&](const Reg64& start, bool write) {
        TestHeldPage(start, 0, write, rcx, rdx);
        c.jc(held, CodeGenerator::T_NEAR);
        c.lea(rax, ptr[start + rsi - 1]);
        TestHeldPage(rax, 0, write, rcx, rdx);
        c.jc(held, CodeGenerator::T_NEAR);
    };
    test(rbx, true);
    if (kind == NxCpu::Aot::Fault::HleCopy) test(rbp, false);
    c.jmp(clear, CodeGenerator::T_NEAR);
    c.L(held);
    c.call(qword[r15 + kStCheckedAccess]);
    RecordHleBlock(kind, generic);
    trap_records.back().id |= NxCpu::Aot::Fault::kSiteChecked;
    c.nop();
    c.L(clear);
}

void OwnCompiler::BindHleBlock(size_t first, Label& finish) {
    if (first == trap_records.size()) return;
    const u32 done = static_cast<u32>(c.getSize());
    c.vzeroupper();
    c.jmp(finish, CodeGenerator::T_NEAR);
    for (size_t i = first; i < trap_records.size(); ++i) {
        trap_records[i].imm = done;
    }
}

void OwnCompiler::EmitHleMemcpy(Label& generic, bool is_memmove) {
    // Only scratch registers (rax, rcx, rdx, r9, r10, ymm0..5, zmm0..1) are modified.
    // For disjoint copies, replaying the whole block on a protected/unmapped page fault is always exact.
    // Multi-page overlapping moves probe all pages before the first destructive store.
    const size_t first_trap = trap_records.size();
    const auto access = [&] { RecordHleBlock(NxCpu::Aot::Fault::HleCopy, generic); };
    Label ret_now, forward_entry, overlap;
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(rsi, 16u * 1024u * 1024u);
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    c.test(rsi, rsi);
    c.jz(ret_now, CodeGenerator::T_NEAR);
    if (is_memmove) {
        c.cmp(rbx, rbp);
        c.je(ret_now, CodeGenerator::T_NEAR);
    }
    EmitHleHeldTest(NxCpu::Aot::Fault::HleCopy, generic);
    // Check overlap: dst - src < len (backward overlap) or src - dst < len (forward overlap).
    c.mov(rax, rbx);
    c.sub(rax, rbp);
    c.cmp(rax, rsi);
    c.jb(is_memmove && !opts.hw_write_track ? overlap : generic, CodeGenerator::T_NEAR);
    c.mov(rax, rbp);
    c.sub(rax, rbx);
    c.cmp(rax, rsi);
    c.jb(is_memmove && !opts.hw_write_track ? overlap : generic, CodeGenerator::T_NEAR);

    // Emit native x86-64 forward copy (zero-frame leaf: rbx=X0=dst, rbp=X1=src, rsi=X2=len, r13=LR, r14=membase)
    // rcx = host dst (r14 + rbx), rdx = host src (r14 + rbp)
    c.L(forward_entry);
    Label lt32, lt16, lt8, lt4, gt64, loop128, tail64, tail_final, done, done_avx, finish;
    Label chunked_copy, chunk_outer, chunk_128;
    c.lea(rcx, ptr[r14 + rbx]);
    c.lea(rdx, ptr[r14 + rbp]);
    c.cmp(rsi, 32);
    c.jb(lt32, CodeGenerator::T_NEAR);
    c.cmp(rsi, 64);
    c.ja(gt64, CodeGenerator::T_NEAR);
    // 32..64 bytes: 2 overlapping 32-byte AVX2 loads/stores (loads precede all stores -> overlap-safe)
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
    const bool has_avx512 = HostHasFastAvx512Zmm();
    c.mov(r9, rsi);
    if (opts.preempt_check) {
        c.cmp(r9, 262144);
        c.ja(chunked_copy, CodeGenerator::T_NEAR);
    }
    c.cmp(r9, 128);
    c.jb(tail64, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop128);
    const auto copy128 = [&] {
        if (has_avx512) {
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
    };
    copy128();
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

    if (opts.preempt_check) {
        // Disjoint copies > 256 KiB (up to 16 MiB): copy in 256 KiB chunks with halt polling between chunks.
        c.L(chunked_copy);
        c.L(chunk_outer);
        c.mov(r10, 262144);
        c.cmp(r9, r10);
        c.cmovb(r10, r9);
        c.and_(r10, static_cast<u32>(-128));  // multiple of 128, guaranteed >= 128 since r9 >= 128
        c.align(16);
        c.L(chunk_128);
        copy128();
        c.add(rdx, 128);
        c.add(rcx, 128);
        c.sub(r9, 128);
        c.sub(r10, 128);
        c.jnz(chunk_128, CodeGenerator::T_AUTO);
        c.cmp(r9, 128);
        c.jb(tail64, CodeGenerator::T_NEAR);
        CompareHalt(c);
        c.jae(chunk_outer, CodeGenerator::T_AUTO);
        c.vzeroupper();
        TrackHleWrites(true);
        c.jmp(generic, CodeGenerator::T_NEAR);
    }

    if (is_memmove && !opts.hw_write_track) {
        Label overlap_bwd;
        c.L(overlap);
        if (opts.preempt_check) {
            c.cmp(rsi, 262144);
            c.ja(generic, CodeGenerator::T_NEAR);
        }
        c.lea(rcx, ptr[r14 + rbx]);
        c.lea(rdx, ptr[r14 + rbp]);
        if (opts.fastmem_traps) {
            // For a single-page move the first load and first store already
            // check both permissions before changing any source byte.
            Label ready;
            c.lea(rax, ptr[rcx + rsi - 1]);
            c.lea(r9, ptr[rdx + rsi - 1]);
            c.xor_(rax, rcx);
            c.xor_(r9, rdx);
            c.or_(rax, r9);
            c.test(rax, static_cast<u32>(-4096));
            c.jz(ready, CodeGenerator::T_NEAR);

            // Probe each page once before a multi-page move. A fault here
            // can still restart at the guest entry.
            const auto probe = [&](const Reg64& cursor, bool write) {
                Label next;
                c.mov(r9, cursor);
                c.lea(r10, ptr[cursor + rsi - 1]);
                c.L(next);
                access();
                if (write) {
                    c.lock();
                    c.or_(byte[r9], 0);
                } else {
                    c.mov(al, byte[r9]);
                }
                c.or_(r9, 4095);
                c.inc(r9);
                c.cmp(r9, r10);
                c.jbe(next, CodeGenerator::T_AUTO);
            };
            probe(rdx, false);
            probe(rcx, true);
            c.L(ready);
        }
        // Short paths load the complete source before storing.
        c.cmp(rsi, 64);
        c.jbe(forward_entry, CodeGenerator::T_NEAR);
        c.cmp(rbx, rbp);
        c.ja(overlap_bwd, CodeGenerator::T_NEAR);

        // Forward overlap (src > dst).
        // Preserve the tail before the forward loop overwrites its source.
        access(); c.vmovdqu(ymm4, yword[rdx + rsi - 64]);
        access(); c.vmovdqu(ymm5, yword[rdx + rsi - 32]);
        Label fwd_loop128, fwd_tail64, fwd_final;
        c.mov(r9, rsi);
        c.cmp(r9, 128);
        c.jb(fwd_tail64, CodeGenerator::T_AUTO);
        c.align(16);
        c.L(fwd_loop128);
        copy128();
        c.add(rdx, 128);
        c.add(rcx, 128);
        c.sub(r9, 128);
        c.cmp(r9, 128);
        c.jae(fwd_loop128, CodeGenerator::T_AUTO);
        c.L(fwd_tail64);
        c.test(r9, r9);
        c.jz(done_avx, CodeGenerator::T_NEAR);
        c.cmp(r9, 64);
        c.jbe(fwd_final, CodeGenerator::T_AUTO);
        access(); c.vmovdqu(ymm0, yword[rdx]);
        access(); c.vmovdqu(ymm1, yword[rdx + 32]);
        access(); c.vmovdqu(yword[rcx], ymm0);
        access(); c.vmovdqu(yword[rcx + 32], ymm1);
        c.L(fwd_final);
        c.lea(rcx, ptr[r14 + rbx]);
        access(); c.vmovdqu(yword[rcx + rsi - 64], ymm4);
        access(); c.vmovdqu(yword[rcx + rsi - 32], ymm5);
        c.vzeroupper();
        c.jmp(finish, CodeGenerator::T_NEAR);

        c.L(overlap_bwd);
        // Likewise preserve the head before the backward loop.
        access(); c.vmovdqu(ymm4, yword[rdx]);
        access(); c.vmovdqu(ymm5, yword[rdx + 32]);
        Label bwd_loop128, bwd_tail64, bwd_final;
        c.add(rcx, rsi);
        c.add(rdx, rsi);
        c.mov(r9, rsi);
        c.cmp(r9, 128);
        c.jb(bwd_tail64, CodeGenerator::T_AUTO);
        c.align(16);
        c.L(bwd_loop128);
        c.sub(rdx, 128);
        c.sub(rcx, 128);
        copy128();
        c.sub(r9, 128);
        c.cmp(r9, 128);
        c.jae(bwd_loop128, CodeGenerator::T_AUTO);
        c.L(bwd_tail64);
        c.test(r9, r9);
        c.jz(done_avx, CodeGenerator::T_NEAR);
        c.cmp(r9, 64);
        c.jbe(bwd_final, CodeGenerator::T_AUTO);
        access(); c.vmovdqu(ymm0, yword[rdx - 32]);
        access(); c.vmovdqu(ymm1, yword[rdx - 64]);
        access(); c.vmovdqu(yword[rcx - 32], ymm0);
        access(); c.vmovdqu(yword[rcx - 64], ymm1);
        c.L(bwd_final);
        c.lea(rcx, ptr[r14 + rbx]);
        access(); c.vmovdqu(yword[rcx], ymm4);
        access(); c.vmovdqu(yword[rcx + 32], ymm5);
        c.vzeroupper();
        c.jmp(finish, CodeGenerator::T_NEAR);
    }

    // 0..31 bytes (all loads precede all stores -> overlap-safe)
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
    access(); c.mov(al, byte[rdx]);
    c.mov(r9, rsi);
    c.shr(r9, 1);
    access(); c.mov(r9b, byte[rdx + r9]);
    access(); c.mov(r10b, byte[rdx + rsi - 1]);
    access(); c.mov(byte[rcx], al);
    c.mov(rdx, rsi);
    c.shr(rdx, 1);
    access(); c.mov(byte[rcx + rdx], r9b);
    access(); c.mov(byte[rcx + rsi - 1], r10b);
    c.jmp(finish, CodeGenerator::T_NEAR);

    c.L(finish);
    TrackHleWrites(false);
    c.L(ret_now);
    c.mov(rax, r13);
    c.ret();
    BindHleBlock(first_trap, finish);
}

void OwnCompiler::EmitHleMemset(Label& generic) {
    // Only scratch registers are modified, and memset is idempotent so replaying
    // from `generic` on a protected/unmapped page fault is always exact.
    const size_t first_trap = trap_records.size();
    const auto access = [&] { RecordHleBlock(NxCpu::Aot::Fault::HleFill, generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(rsi, 262144);  // bound time until the next cooperative poll
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    // Zero-frame leaf: rbx=X0=dst, rbp=X1=byte, rsi=X2=len, r13=LR, r14=membase.
    Label lt32, lt16, lt8, lt4, gt64, loop128, tail64, tail_final, ret_zero, finish;
    c.test(rsi, rsi);
    c.jz(ret_zero, CodeGenerator::T_NEAR);
    EmitHleHeldTest(NxCpu::Aot::Fault::HleFill, generic);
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
    const bool has_avx512 = HostHasFastAvx512Zmm();
    if (has_avx512) {
        c.vinserti64x4(zmm0, zmm0, ymm0, 1);
    }
    c.mov(r9, rsi);
    c.cmp(r9, 128);
    c.jb(tail64, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop128);
    if (has_avx512) {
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

    c.L(finish);
    c.vzeroupper();
    TrackHleWrites(false);
    c.L(ret_zero);
    c.mov(rax, r13);
    c.ret();
    BindHleBlock(first_trap, finish);
}

// X0 is the destination. On preemption rcx points just beyond the copied
// prefix, otherwise X2 is the number of bytes written. Only scratch registers
// are used, so even a cold page needs no host call or stack frame.
void OwnCompiler::TrackHleWrites(bool partial) {
    if (opts.hw_write_track) return;
    Label loop, next, done;
    c.mov(r9, rbx);
    c.shr(r9, 12);
    if (partial) {
        c.lea(r10, ptr[rcx - 1]);
        c.sub(r10, r14);
    } else {
        c.lea(r10, ptr[rbx + rsi - 1]);
    }
    c.shr(r10, 12);
    c.cmp(r10, r9);
    c.jb(done, CodeGenerator::T_NEAR);
    c.mov(rax, qword[r15 + kStWtMap]);
    c.L(loop);
    c.cmp(r9, qword[r15 + kStWtPages]);
    c.jae(done, CodeGenerator::T_NEAR);
    c.cmp(byte[rax + r9], 0);
    c.jne(next, CodeGenerator::T_NEAR);
    c.mov(rcx, r9);
    MarkDirtyPage(rcx, rax, rdx);
    c.L(next);
    c.inc(r9);
    c.cmp(r9, r10);
    c.jbe(loop, CodeGenerator::T_AUTO);
    c.L(done);
}

namespace {

bool ReadRoCallback(void* ctx, u64 va, void* dst, size_t n) {
    const CodeBlockReader* reader = static_cast<const CodeBlockReader*>(ctx);
    if (!reader || !(*reader)) return false;
    return (*reader)(va, static_cast<uint8_t*>(dst), n);
}

}  // namespace

HleKind OwnCompiler::DetectExtraHle() {
    if (host_entry || !opts.hle_mem || fn.blocks.empty()) {
        return HleKind::None;
    }
    const NxCpu::Aot::IrInterp::RoReader ro{
        (read_ro && *read_ro) ? &ReadRoCallback : nullptr,
        const_cast<CodeBlockReader*>(read_ro),
    };

    // 0. Native nn::os SDK primitives (may have calls/SVCs on slow paths and save X19..X30 on stack).
    if (fn.blocks.size() <= 96) {
        bool has_tpidr = false;
        bool has_excl32_r = false;
        bool has_excl32_w = false;
        bool has_smulh_or_div = false;
        bool has_fp_s64_to_f32 = false;
        bool has_fp_div32 = false;
        bool has_mem64_r = false;
        bool writes_q8_15 = false;
        u32 os_read_gprs = 0;
        u32 os_written_gprs = 0;
        u32 os_written_qs = 0;
        for (const BlockRec& b : fn.blocks) {
            for (u32 k = 0; k < b.num_insts; ++k) {
                const InstRec& i = fn.insts[b.first_inst + k];
                const u16 o = i.opcode;
                if (o == O(Op::A64GetTPIDRRO) || o == O(Op::A64GetTPIDR)) has_tpidr = true;
                else if (o == O(Op::A64ExclusiveReadMemory32)) has_excl32_r = true;
                else if (o == O(Op::A64ExclusiveWriteMemory32)) has_excl32_w = true;
                else if (o == O(Op::SignedMultiplyHigh64) || o == O(Op::SignedDiv64)) has_smulh_or_div = true;
                else if (o == O(Op::FPFixedS64ToSingle)) has_fp_s64_to_f32 = true;
                else if (o == O(Op::FPDiv32)) has_fp_div32 = true;
                else if (o == O(Op::A64ReadMemory64)) has_mem64_r = true;
                const int gg = GuestGprOf(i);
                if (gg >= 0 && gg < 31) {
                    if (IsGuestWrite(i)) os_written_gprs |= 1u << gg;
                    else os_read_gprs |= 1u << gg;
                }
                const int gq = GuestQOf(i);
                if (gq >= 0 && gq < 32 && IsGuestWrite(i)) {
                    if (gq >= 8 && gq < 16) writes_q8_15 = true;
                    os_written_qs |= 1u << gq;
                }
            }
        }
        if (!writes_q8_15) {
            if (has_tpidr && has_excl32_r && has_excl32_w && (os_read_gprs & 1u) != 0) {
                if (NxCpu::Aot::IrInterp::BehavesAsOsMutexLock<FunctionIR, BlockKind>(fn, hle_os_mutex)) {
                    return HleKind::OsMutexLock;
                }
                if (NxCpu::Aot::IrInterp::BehavesAsOsMutexUnlock<FunctionIR, BlockKind>(fn, hle_os_mutex)) {
                    return HleKind::OsMutexUnlock;
                }
            }
            if (has_smulh_or_div && (os_read_gprs & 3u) != 0) {
                if (has_fp_s64_to_f32 && has_fp_div32 && has_mem64_r && (os_written_qs & 1u) != 0) {
                    if (NxCpu::Aot::IrInterp::BehavesAsOsTickSeconds<FunctionIR, BlockKind>(fn, ro, hle_os_clock)) {
                        return HleKind::OsTickSeconds;
                    }
                }
                if ((os_written_gprs & 1u) != 0 && !has_fp_s64_to_f32) {
                    if (NxCpu::Aot::IrInterp::BehavesAsOsTicksToNs<FunctionIR, BlockKind>(fn, ro, hle_os_clock)) {
                        return HleKind::OsTicksToNs;
                    }
                }
            }
        }
    }

    if (has_calls) {
        return HleKind::None;
    }
    if (gpr_live_in.empty() || (gpr_live_in[0] & ~(1u << 30)) != 0) {
        return HleKind::None;
    }
    bool has_any_loop = false;
    for (bool h : is_loop_header) {
        if (h) has_any_loop = true;
    }

    u32 read_gprs = 0;
    u32 written_gprs = 0;
    u32 read_qs = 0;
    u32 written_qs = 0;
    bool has_mem_read = false;
    bool has_mem_write = false;
    bool has_fp_scalar = false;
    bool has_sp_write = false;
    bool writes_callee_gpr = false;
    bool has_xor_or_crc_hint = false;

    for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
        const BlockRec& b = fn.blocks[bi];
        const BlockKind bk = static_cast<BlockKind>(b.kind);
        if (bk != BlockKind::Jump && bk != BlockKind::Cond && bk != BlockKind::CheckBit && bk != BlockKind::Return) {
            return HleKind::None;
        }
        for (u32 k = 0; k < b.num_insts; ++k) {
            const InstRec& i = fn.insts[b.first_inst + k];
            const u16 o = i.opcode;
            if (o == O(Op::Void) || o == O(Op::Identity)) continue;
            if (o == O(Op::A64CallSupervisor) || o == O(Op::A64ExceptionRaised) ||
                o == O(Op::A64DataMemoryBarrier) || o == O(Op::A64DataSynchronizationBarrier) ||
                o == O(Op::A64InstructionSynchronizationBarrier) ||
                o == O(Op::A64GetFPSR) || o == O(Op::A64SetFPSR) ||
                o == O(Op::A64GetFPCR) || o == O(Op::A64SetFPCR)) {
                return HleKind::None;
            }
            if (o == O(Op::A64SetSP)) {
                has_sp_write = true;
            }
            if (o == O(Op::A64ReadMemory8) || o == O(Op::A64ReadMemory16) ||
                o == O(Op::A64ReadMemory32) || o == O(Op::A64ReadMemory64) ||
                o == O(Op::A64ReadMemory128)) {
                has_mem_read = true;
            } else if (o == O(Op::A64WriteMemory8) || o == O(Op::A64WriteMemory16) ||
                       o == O(Op::A64WriteMemory32) || o == O(Op::A64WriteMemory64) ||
                       o == O(Op::A64WriteMemory128)) {
                has_mem_write = true;
            }
            if (IsFpScalar(o) || o == O(Op::FPCompare32) || o == O(Op::FPCompare64) ||
                o == O(Op::FPSingleToDouble) || o == O(Op::FPDoubleToSingle)) {
                has_fp_scalar = true;
            }
            if (o == O(Op::Eor32) || o == O(Op::Eor64)) {
                has_xor_or_crc_hint = true;
            }
            const int gg = GuestGprOf(i);
            if (gg >= 0 && gg < 31) {
                if (IsGuestWrite(i)) {
                    if (gg >= 19) writes_callee_gpr = true;
                    written_gprs |= 1u << gg;
                } else {
                    read_gprs |= 1u << gg;
                }
            }
            const int gq = GuestQOf(i);
            if (gq >= 0 && gq < 32) {
                if (IsGuestWrite(i)) {
                    if (gq >= 8 && gq < 16) return HleKind::None;
                    written_qs |= 1u << gq;
                } else {
                    read_qs |= 1u << gq;
                }
            }
        }
    }

    // 1. Read-only memory/string & CRC32 leaf loops (no FP scalar, writes X0, preserves X19..X30 without spilling)
    if (!writes_callee_gpr && has_any_loop && has_mem_read && !has_fp_scalar && (written_gprs & 1u) != 0) {
        if (!has_mem_write && !has_sp_write) {
            static const Xbyak::util::Cpu cpu;
            if (cpu.has(Xbyak::util::Cpu::tAVX2)) {
                if ((read_gprs & 7u) == 7u) {
                    bool sext64 = false;
                    if (NxCpu::Aot::IrInterp::BehavesAsMemcmp<FunctionIR, BlockKind>(fn, sext64)) {
                        return sext64 ? HleKind::MemcmpS64 : HleKind::MemcmpU32;
                    }
                    if (NxCpu::Aot::IrInterp::BehavesAsStrncmp<FunctionIR, BlockKind>(fn, sext64)) {
                        return sext64 ? HleKind::StrncmpS64 : HleKind::StrncmpU32;
                    }
                    if (NxCpu::Aot::IrInterp::BehavesAsMemchr<FunctionIR, BlockKind>(fn)) {
                        return HleKind::Memchr;
                    }
                }
                if ((read_gprs & 3u) == 3u) {
                    bool sext64 = false;
                    if (NxCpu::Aot::IrInterp::BehavesAsStrcmp<FunctionIR, BlockKind>(fn, sext64)) {
                        return sext64 ? HleKind::StrcmpS64 : HleKind::StrcmpU32;
                    }
                    if (NxCpu::Aot::IrInterp::BehavesAsStrnlen<FunctionIR, BlockKind>(fn)) {
                        return HleKind::Strnlen;
                    }
                    if (NxCpu::Aot::IrInterp::BehavesAsStrchr<FunctionIR, BlockKind>(fn)) {
                        return HleKind::Strchr;
                    }
                }
                if ((read_gprs & 1u) != 0) {
                    if (NxCpu::Aot::IrInterp::BehavesAsStrlen<FunctionIR, BlockKind>(fn)) {
                        return HleKind::Strlen;
                    }
                }
            }
        }
        if (has_xor_or_crc_hint && (read_gprs & 3u) == 3u) {
            const NxCpu::Aot::IrInterp::Crc32Match cm =
                NxCpu::Aot::IrInterp::BehavesAsCrc32<FunctionIR, BlockKind>(fn, ro);
            if (cm != NxCpu::Aot::IrInterp::Crc32Match::None) {
                static const Xbyak::util::Cpu cpu;
                const bool is_c = static_cast<u8>(cm) >= static_cast<u8>(NxCpu::Aot::IrInterp::Crc32Match::Crc32cDataLen);
                if (!is_c || cpu.has(Xbyak::util::Cpu::tSSE42)) {
                    return static_cast<HleKind>(static_cast<u8>(HleKind::Crc32IeeeDataLen) +
                                                static_cast<u8>(cm) - 1u);
                }
            }
        }
    }

    // 2. Pure FP32 / FP64 libm leaf functions: reads Q0 (and optionally Q1), writes Q0, no non-stack memory writes
    if (!writes_callee_gpr && has_fp_scalar && (read_qs & 1u) != 0 && (written_qs & 1u) != 0 &&
        (!has_mem_write || has_sp_write) && fn.blocks.size() <= 64) {
        NxCpu::Aot::IrInterp::MathMatch mm =
            NxCpu::Aot::IrInterp::ProbeMath<float, FunctionIR, BlockKind>(fn, ro);
        if (mm == NxCpu::Aot::IrInterp::MathMatch::None) {
            mm = NxCpu::Aot::IrInterp::ProbeMath<double, FunctionIR, BlockKind>(fn, ro);
        }
        if (mm != NxCpu::Aot::IrInterp::MathMatch::None) {
            return static_cast<HleKind>(static_cast<u8>(HleKind::MathSinf) + static_cast<u8>(mm) - 1u);
        }
    }

    // 3. Embedded LZ4_decompress_safe(src=X0, dst=X1, compressedSize=W2, dstCapacity=W3) -> W0
    if (has_any_loop && has_mem_read && has_mem_write && !has_fp_scalar &&
        (read_gprs & 15u) == 15u && (written_gprs & 1u) != 0 &&
        (!writes_callee_gpr || has_sp_write) && fn.blocks.size() >= 4 && fn.blocks.size() <= 96) {
        if (NxCpu::Aot::IrInterp::BehavesAsLz4Decompress<FunctionIR, BlockKind>(fn, ro)) {
            return HleKind::Lz4DecompressSafe;
        }
    }

    return HleKind::None;
}

void OwnCompiler::EmitHleStrlen(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    // Zero-frame leaf: rbx=X0=s, r13=LR, r14=membase. Keep rbx untouched until return.
    Label loop32, found_first, found_loop, fallback_vzu;
    c.mov(r10, rbx);
    c.mov(rcx, rbx);
    c.and_(ecx, 31);
    c.mov(r9, rbx);
    c.and_(r9, ~31u);
    c.vpxor(ymm0, ymm0, ymm0);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + r9]);
    c.vpmovmskb(eax, ymm1);
    c.shr(eax, cl);
    c.test(eax, eax);
    c.jnz(found_first, CodeGenerator::T_NEAR);
    c.add(r9, 32);
    c.align(16);
    c.L(loop32);
    if (opts.preempt_check) {
        c.mov(rax, r9);
        c.sub(rax, r10);
        c.cmp(rax, 262144);
        c.ja(fallback_vzu, CodeGenerator::T_NEAR);
    }
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + r9]);
    c.vpmovmskb(eax, ymm1);
    c.test(eax, eax);
    c.jnz(found_loop, CodeGenerator::T_NEAR);
    c.add(r9, 32);
    c.jmp(loop32, CodeGenerator::T_AUTO);

    c.L(found_first);
    c.bsf(eax, eax);
    c.mov(rbx, rax);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(found_loop);
    c.bsf(eax, eax);
    c.sub(r9, r10);
    c.add(r9, rax);
    c.mov(rbx, r9);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    if (opts.preempt_check) {
        c.L(fallback_vzu);
        c.vzeroupper();
        c.jmp(generic, CodeGenerator::T_NEAR);
    }
}

void OwnCompiler::EmitHleStrnlen(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(rbp, 262144);
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    Label ret_zero_novzu, ret_max, next_blk, loop32, found_loop;
    c.test(rbp, rbp);
    c.jz(ret_zero_novzu, CodeGenerator::T_NEAR);
    c.lea(r10, ptr[rbx + rbp]);
    c.cmp(r10, rbx);
    c.jb(generic, CodeGenerator::T_NEAR);  // 64-bit wrap guard

    c.vpxor(ymm0, ymm0, ymm0);
    c.mov(r9, rbx);
    c.and_(r9, ~31u);
    c.mov(rcx, rbx);
    c.and_(ecx, 31);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + r9]);
    c.vpmovmskb(eax, ymm1);
    c.shr(eax, cl);
    c.test(eax, eax);
    c.jz(next_blk, CodeGenerator::T_NEAR);
    c.bsf(eax, eax);
    c.cmp(rax, rbp);
    c.cmovae(rax, rbp);
    c.mov(rbx, rax);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(next_blk);
    c.add(r9, 32);
    c.cmp(r9, r10);
    c.jae(ret_max, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop32);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + r9]);
    c.vpmovmskb(eax, ymm1);
    c.test(eax, eax);
    c.jnz(found_loop, CodeGenerator::T_NEAR);
    c.add(r9, 32);
    c.cmp(r9, r10);
    c.jb(loop32, CodeGenerator::T_AUTO);
    c.L(ret_max);
    c.mov(rbx, rbp);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(found_loop);
    c.bsf(eax, eax);
    c.add(r9, rax);
    c.cmp(r9, r10);
    c.jae(ret_max, CodeGenerator::T_AUTO);
    c.sub(r9, rbx);
    c.mov(rbx, r9);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(ret_zero_novzu);
    c.xor_(ebx, ebx);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleStrchr(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    Label loop32, found_first, found_loop, ret_null, fallback_vzu;
    c.vpxor(ymm0, ymm0, ymm0);
    c.vmovd(xmm2, ebp);
    c.vpbroadcastb(ymm2, xmm2);
    c.mov(r9, rbx);
    c.mov(rcx, rbx);
    c.and_(ecx, 31);
    c.and_(r9, ~31u);
    access(); c.vmovdqa(ymm1, yword[r14 + r9]);
    c.vpcmpeqb(ymm3, ymm1, ymm2);
    c.vpmovmskb(edx, ymm3);
    c.vpcmpeqb(ymm1, ymm1, ymm0);
    c.vpmovmskb(eax, ymm1);
    c.shr(eax, cl);
    c.shr(edx, cl);
    c.mov(r10d, eax);
    c.or_(r10d, edx);
    c.jnz(found_first, CodeGenerator::T_NEAR);
    c.add(r9, 32);
    c.align(16);
    c.L(loop32);
    if (opts.preempt_check) {
        c.mov(rax, r9);
        c.sub(rax, rbx);
        c.cmp(rax, 262144);
        c.ja(fallback_vzu, CodeGenerator::T_NEAR);
    }
    access(); c.vmovdqa(ymm1, yword[r14 + r9]);
    c.vpcmpeqb(ymm3, ymm1, ymm2);
    c.vpmovmskb(edx, ymm3);
    c.vpcmpeqb(ymm1, ymm1, ymm0);
    c.vpmovmskb(eax, ymm1);
    c.mov(r10d, eax);
    c.or_(r10d, edx);
    c.jnz(found_loop, CodeGenerator::T_NEAR);
    c.add(r9, 32);
    c.jmp(loop32, CodeGenerator::T_AUTO);

    c.L(found_first);
    c.bsf(r10d, r10d);
    c.bt(edx, r10d);
    c.jnc(ret_null, CodeGenerator::T_AUTO);
    c.add(rbx, r10);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(found_loop);
    c.bsf(r10d, r10d);
    c.bt(edx, r10d);
    c.jnc(ret_null, CodeGenerator::T_AUTO);
    c.add(r9, r10);
    c.mov(rbx, r9);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(ret_null);
    c.xor_(ebx, ebx);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    if (opts.preempt_check) {
        c.L(fallback_vzu);
        c.vzeroupper();
        c.jmp(generic, CodeGenerator::T_NEAR);
    }
}

void OwnCompiler::EmitHleStrncmp(Label& generic, bool sext64) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(rsi, 262144);
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    Label loop32, scalar_step, scalar_loop, found_diff, diff_scalar, ret_zero_vzu, ret_zero;
    c.test(rsi, rsi);
    c.jz(ret_zero, CodeGenerator::T_NEAR);
    c.lea(rcx, ptr[r14 + rbx]);
    c.lea(rdx, ptr[r14 + rbp]);
    c.mov(r9, rsi);
    c.vpxor(ymm0, ymm0, ymm0);
    c.align(16);
    c.L(loop32);
    c.cmp(r9, 32);
    c.jb(scalar_step, CodeGenerator::T_NEAR);
    c.mov(eax, ecx);
    c.and_(eax, 4095);
    c.cmp(eax, 4064);
    c.ja(scalar_step, CodeGenerator::T_NEAR);
    c.mov(eax, edx);
    c.and_(eax, 4095);
    c.cmp(eax, 4064);
    c.ja(scalar_step, CodeGenerator::T_NEAR);
    access(); c.vmovdqu(ymm1, yword[rcx]);
    access(); c.vpcmpeqb(ymm2, ymm1, yword[rdx]);
    c.vpcmpeqb(ymm3, ymm1, ymm0);
    c.vpandn(ymm2, ymm3, ymm2);
    c.vpmovmskb(eax, ymm2);
    c.not_(eax);
    c.test(eax, eax);
    c.jnz(found_diff, CodeGenerator::T_NEAR);
    c.add(rcx, 32);
    c.add(rdx, 32);
    c.sub(r9, 32);
    c.jnz(loop32, CodeGenerator::T_AUTO);
    c.L(ret_zero_vzu);
    c.vzeroupper();
    c.L(ret_zero);
    c.xor_(ebx, ebx);
    c.mov(rax, r13);
    c.ret();

    c.L(found_diff);
    c.bsf(eax, eax);
    access(); c.movzx(r10d, byte[rcx + rax]);
    access(); c.movzx(eax, byte[rdx + rax]);
    c.sub(r10d, eax);
    if (sext64) c.movsxd(rbx, r10d);
    else c.mov(ebx, r10d);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(scalar_step);
    c.L(scalar_loop);
    access(); c.movzx(eax, byte[rcx]);
    access(); c.movzx(r10d, byte[rdx]);
    c.sub(eax, r10d);
    c.jnz(diff_scalar, CodeGenerator::T_AUTO);
    c.test(r10d, r10d);
    c.jz(ret_zero_vzu, CodeGenerator::T_AUTO);
    c.inc(rcx);
    c.inc(rdx);
    c.dec(r9);
    c.jz(ret_zero_vzu, CodeGenerator::T_AUTO);
    c.cmp(r9, 32);
    c.jb(scalar_loop, CodeGenerator::T_AUTO);
    c.mov(eax, ecx);
    c.and_(eax, 4095);
    c.cmp(eax, 4064);
    c.ja(scalar_loop, CodeGenerator::T_AUTO);
    c.mov(eax, edx);
    c.and_(eax, 4095);
    c.cmp(eax, 4064);
    c.ja(scalar_loop, CodeGenerator::T_AUTO);
    c.jmp(loop32, CodeGenerator::T_NEAR);

    c.L(diff_scalar);
    if (sext64) c.movsxd(rbx, eax);
    else c.mov(ebx, eax);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleMemchr(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(rsi, 262144);
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    Label ret_null_novzu, ret_null, next_blk, loop32, found_loop;
    c.test(rsi, rsi);
    c.jz(ret_null_novzu, CodeGenerator::T_NEAR);
    c.lea(r10, ptr[rbx + rsi]);
    c.cmp(r10, rbx);
    c.jb(generic, CodeGenerator::T_NEAR);  // 64-bit wrap guard

    c.vmovd(xmm0, ebp);
    c.vpbroadcastb(ymm0, xmm0);
    c.mov(r9, rbx);
    c.and_(r9, ~31u);
    c.mov(rcx, rbx);
    c.and_(ecx, 31);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + r9]);
    c.vpmovmskb(eax, ymm1);
    c.shr(eax, cl);
    c.test(eax, eax);
    c.jz(next_blk, CodeGenerator::T_NEAR);
    c.bsf(eax, eax);
    c.cmp(rax, rsi);
    c.jae(ret_null, CodeGenerator::T_NEAR);
    c.add(rbx, rax);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(next_blk);
    c.add(r9, 32);
    c.cmp(r9, r10);
    c.jae(ret_null, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop32);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + r9]);
    c.vpmovmskb(eax, ymm1);
    c.test(eax, eax);
    c.jnz(found_loop, CodeGenerator::T_NEAR);
    c.add(r9, 32);
    c.cmp(r9, r10);
    c.jb(loop32, CodeGenerator::T_AUTO);
    c.jmp(ret_null, CodeGenerator::T_NEAR);

    c.L(found_loop);
    c.bsf(eax, eax);
    c.add(r9, rax);
    c.cmp(r9, r10);
    c.jae(ret_null, CodeGenerator::T_NEAR);
    c.mov(rbx, r9);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(ret_null);
    c.vzeroupper();
    c.L(ret_null_novzu);
    c.xor_(ebx, ebx);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleMemcmp(Label& generic, bool sext64) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(rsi, 262144);
        c.ja(generic, CodeGenerator::T_NEAR);
    }
    Label lt32, loop32, scalar_loop, found_diff, diff_scalar, ret_zero_vzu, ret_zero;
    c.test(rsi, rsi);
    c.jz(ret_zero, CodeGenerator::T_NEAR);
    c.lea(rcx, ptr[r14 + rbx]);
    c.lea(rdx, ptr[r14 + rbp]);
    c.mov(r9, rsi);
    c.cmp(r9, 32);
    c.jb(lt32, CodeGenerator::T_NEAR);
    c.align(16);
    c.L(loop32);
    access(); c.vmovdqu(ymm0, yword[rcx]);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[rdx]);
    c.vpmovmskb(eax, ymm1);
    c.not_(eax);
    c.test(eax, eax);
    c.jnz(found_diff, CodeGenerator::T_NEAR);
    c.add(rcx, 32);
    c.add(rdx, 32);
    c.sub(r9, 32);
    c.cmp(r9, 32);
    c.jae(loop32, CodeGenerator::T_AUTO);
    c.test(r9, r9);
    c.jz(ret_zero_vzu, CodeGenerator::T_NEAR);
    // Final overlapping 32-byte tail (safe because rsi >= 32 and r9 < 32)
    c.sub(rcx, 32);
    c.add(rcx, r9);
    c.sub(rdx, 32);
    c.add(rdx, r9);
    access(); c.vmovdqu(ymm0, yword[rcx]);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[rdx]);
    c.vpmovmskb(eax, ymm1);
    c.not_(eax);
    c.test(eax, eax);
    c.jnz(found_diff, CodeGenerator::T_NEAR);
    c.L(ret_zero_vzu);
    c.vzeroupper();
    c.L(ret_zero);
    c.xor_(ebx, ebx);
    c.mov(rax, r13);
    c.ret();

    c.L(found_diff);
    c.bsf(eax, eax);
    access(); c.movzx(r10d, byte[rcx + rax]);
    access(); c.movzx(eax, byte[rdx + rax]);
    c.sub(r10d, eax);
    if (sext64) c.movsxd(rbx, r10d);
    else c.mov(ebx, r10d);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(lt32);
    c.L(scalar_loop);
    access(); c.movzx(eax, byte[rcx]);
    access(); c.movzx(r10d, byte[rdx]);
    c.sub(eax, r10d);
    c.jnz(diff_scalar, CodeGenerator::T_AUTO);
    c.inc(rcx);
    c.inc(rdx);
    c.dec(r9);
    c.jnz(scalar_loop, CodeGenerator::T_AUTO);
    c.xor_(ebx, ebx);
    c.mov(rax, r13);
    c.ret();

    c.L(diff_scalar);
    if (sext64) c.movsxd(rbx, eax);
    else c.mov(ebx, eax);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleStrcmp(Label& generic, bool sext64) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    Label loop, scalar_step, found_diff, diff_scalar, ret_zero, fallback_vzu;
    c.mov(rcx, rbx);
    c.mov(rdx, rbp);
    c.vpxor(ymm2, ymm2, ymm2);
    c.align(16);
    c.L(loop);
    if (opts.preempt_check) {
        c.mov(rax, rcx);
        c.sub(rax, rbx);
        c.cmp(rax, 262144);
        c.ja(fallback_vzu, CodeGenerator::T_NEAR);
    }
    // Page-boundary guard: only do 32-byte vector loads when both cursors stay inside their 4 KiB pages.
    c.mov(eax, ecx);
    c.and_(eax, 4095);
    c.cmp(eax, 4064);
    c.ja(scalar_step, CodeGenerator::T_NEAR);
    c.mov(eax, edx);
    c.and_(eax, 4095);
    c.cmp(eax, 4064);
    c.ja(scalar_step, CodeGenerator::T_NEAR);

    access(); c.vmovdqu(ymm0, yword[r14 + rcx]);
    access(); c.vpcmpeqb(ymm1, ymm0, yword[r14 + rdx]);
    c.vpcmpeqb(ymm0, ymm0, ymm2);
    c.vpandn(ymm1, ymm0, ymm1);  // 0xFF only where a[i] == b[i] && a[i] != 0
    c.vpmovmskb(eax, ymm1);
    c.not_(eax);
    c.test(eax, eax);
    c.jnz(found_diff, CodeGenerator::T_NEAR);
    c.add(rcx, 32);
    c.add(rdx, 32);
    c.jmp(loop, CodeGenerator::T_AUTO);

    c.L(scalar_step);
    access(); c.movzx(eax, byte[r14 + rcx]);
    access(); c.movzx(r10d, byte[r14 + rdx]);
    c.sub(eax, r10d);
    c.jnz(diff_scalar, CodeGenerator::T_NEAR);
    c.test(r10d, r10d);
    c.jz(ret_zero, CodeGenerator::T_NEAR);
    c.inc(rcx);
    c.inc(rdx);
    c.jmp(loop, CodeGenerator::T_AUTO);

    c.L(found_diff);
    c.bsf(eax, eax);
    c.add(rcx, rax);
    c.add(rdx, rax);
    access(); c.movzx(eax, byte[r14 + rcx]);
    access(); c.movzx(r10d, byte[r14 + rdx]);
    c.sub(eax, r10d);
    c.L(diff_scalar);
    if (sext64) c.movsxd(rbx, eax);
    else c.mov(ebx, eax);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    c.L(ret_zero);
    c.xor_(ebx, ebx);
    c.vzeroupper();
    c.mov(rax, r13);
    c.ret();

    if (opts.preempt_check) {
        c.L(fallback_vzu);
        c.vzeroupper();
        c.jmp(generic, CodeGenerator::T_NEAR);
    }
}

void OwnCompiler::EmitHleCrc32(Label& generic, HleKind kind) {
    const auto access = [&] { RecordHleAccess(generic); };
    const bool is_crc32c = static_cast<u8>(kind) >= static_cast<u8>(HleKind::Crc32cDataLen);
    const u8 sub = static_cast<u8>(kind) - (is_crc32c ? static_cast<u8>(HleKind::Crc32cDataLen)
                                                      : static_cast<u8>(HleKind::Crc32IeeeDataLen));
    const Reg64 data_reg = (sub == 1 || sub == 2) ? rbp : rbx;
    const Reg64 len_reg  = (sub == 1 || sub == 2) ? rsi : rbp;
    const bool final_xor = (sub == 0 || sub == 1 || sub == 3);

    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
        c.cmp(len_reg, 262144);
        c.ja(generic, CodeGenerator::T_NEAR);
    }

    // Initialize running CRC32 in eax without touching rbx/rbp/rsi.
    if (sub == 0) {
        c.mov(eax, 0xFFFFFFFFu);
    } else if (sub == 1) {
        c.mov(eax, ebx);
        c.not_(eax);
    } else if (sub == 2) {
        c.mov(eax, ebx);
    } else if (sub == 3) {
        c.mov(eax, esi);
        c.not_(eax);
    } else {
        c.mov(eax, esi);
    }
    c.lea(rdx, ptr[r14 + data_reg]);
    c.mov(r9, len_reg);

    Label loop_bulk, loop1, done;
    if (is_crc32c) {
        c.cmp(r9, 8);
        c.jb(loop1, CodeGenerator::T_NEAR);
        c.align(16);
        c.L(loop_bulk);
        access(); c.crc32(rax, qword[rdx]);
        c.add(rdx, 8);
        c.sub(r9, 8);
        c.cmp(r9, 8);
        c.jae(loop_bulk, CodeGenerator::T_AUTO);
        c.L(loop1);
        c.test(r9, r9);
        c.jz(done, CodeGenerator::T_NEAR);
        access(); c.crc32(eax, byte[rdx]);
        c.inc(rdx);
        c.dec(r9);
        c.jmp(loop1, CodeGenerator::T_AUTO);
    } else {
        c.mov(r10, qword[r15 + kStCrc32Table]);
        c.cmp(r9, 4);
        c.jb(loop1, CodeGenerator::T_NEAR);
        c.align(16);
        c.L(loop_bulk);
        // Slice-by-4 IEEE 802.3 CRC32: 4 parallel table lookups per 4 bytes, 1 fault site.
        access(); c.mov(ecx, dword[rdx]);
        c.xor_(ecx, eax);
        c.vmovd(xmm0, ecx);
        c.movzx(eax, cl);
        c.mov(eax, dword[r10 + rax * 4 + 3072]);
        c.movzx(ecx, ch);
        c.xor_(eax, dword[r10 + rcx * 4 + 2048]);
        c.vpextrb(ecx, xmm0, 2);
        c.xor_(eax, dword[r10 + rcx * 4 + 1024]);
        c.vpextrb(ecx, xmm0, 3);
        c.xor_(eax, dword[r10 + rcx * 4]);
        c.add(rdx, 4);
        c.sub(r9, 4);
        c.cmp(r9, 4);
        c.jae(loop_bulk, CodeGenerator::T_AUTO);
        c.L(loop1);
        c.test(r9, r9);
        c.jz(done, CodeGenerator::T_NEAR);
        access(); c.movzx(ecx, byte[rdx]);
        c.xor_(cl, al);
        c.shr(eax, 8);
        c.xor_(eax, dword[r10 + rcx * 4]);
        c.inc(rdx);
        c.dec(r9);
        c.jmp(loop1, CodeGenerator::T_AUTO);
    }

    c.L(done);
    if (final_xor) c.not_(eax);
    c.mov(ebx, eax);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleMath(Label& generic, HleKind kind) {
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    // Only take the host libm fast path under default FPCR (RN, no FZ/DN/IDE).
    c.cmp(dword[r15 + offsetof(AotGuestState, fpcr)], 0);
    c.jne(generic, CodeGenerator::T_NEAR);
    const u32 idx = static_cast<u32>(kind) - static_cast<u32>(HleKind::MathSinf);
    const bool is_f64 = kind >= HleKind::MathSin;
    const bool is_2arg = (kind >= HleKind::MathAtan2f && kind <= HleKind::MathFmodf) ||
                         (kind >= HleKind::MathAtan2 && kind <= HleKind::MathFmod);
    // Entry rsp % 16 == 8 -> sub rsp, 56 gives rsp % 16 == 0 (32B shadow + save r8 & r11).
    c.sub(rsp, 56);
    c.mov(qword[rsp + 32], r8);
    if (PinX8()) c.mov(qword[rsp + 40], r11);
    c.vmovaps(xmm0, Xmm(kGlobalXmmPins[0].second));
    if (is_2arg) c.vmovaps(xmm1, Xmm(kGlobalXmmPins[1].second));
    c.mov(rax, qword[r15 + kStHleMath]);
    c.call(qword[rax + idx * 8]);
    if (opts.FloatTraps()) {
        // An invalid operation there left the exception masked
        Label unmasked;
        c.vstmxcsr(dword[r15 + offsetof(AotGuestState, pad_tail)]);
        c.test(byte[r15 + offsetof(AotGuestState, pad_tail)], NxCpu::Aot::Fault::kMxcsrInvalidMask);
        c.jz(unmasked);
        MaskInvalid(false);
        c.L(unmasked);
    }
    // AArch64 scalar FP write into S0/D0 zeroes upper 96/64 bits of Q0.
    if (is_f64) {
        c.vmovq(Xmm(kGlobalXmmPins[0].second), xmm0);
    } else {
        c.vmovd(eax, xmm0);
        c.vmovd(Xmm(kGlobalXmmPins[0].second), eax);
    }
    c.mov(r8, qword[rsp + 32]);
    if (PinX8()) c.mov(r11, qword[rsp + 40]);
    c.add(rsp, 56);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleLz4(Label& generic) {
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    // Entry rsp % 16 == 8 -> sub rsp, 88 gives rsp % 16 == 0:
    //   [rsp+0..31]  ms_abi shadow space
    //   [rsp+32..55] AotHleLz4Args { src_va, dst_va, src_size, dst_cap }
    //   [rsp+56]     saved r8 (X19)
    //   [rsp+64]     saved r11 (X8 when PinX8)
    c.sub(rsp, 88);
    c.mov(qword[rsp + 32], rbx);
    c.mov(qword[rsp + 40], rbp);
    c.mov(dword[rsp + 48], esi);
    c.mov(dword[rsp + 52], edi);
    c.mov(qword[rsp + 56], r8);
    if (PinX8()) c.mov(qword[rsp + 64], r11);
    c.mov(rcx, r15);
    c.mov(rdx, r14);
    c.lea(r8, ptr[rsp + 32]);
    c.call(qword[r15 + kStHleLz4]);
    c.mov(r8, qword[rsp + 56]);
    if (PinX8()) c.mov(r11, qword[rsp + 64]);
    c.add(rsp, 88);
    c.test(rax, rax);
    c.js(generic, CodeGenerator::T_NEAR);
    c.mov(ebx, eax);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleMutexLock(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    hle_fast_entry_off = c.getSize();
    // Unaligned mutex address falls back to guest code (which handles AArch64 alignment / page crossing).
    c.test(bl, 3);
    c.jnz(generic, CodeGenerator::T_NEAR);
    c.mov(rax, qword[r15 + (hle_os_mutex.use_tpidrro ? kStTpidrro : kStTpidr)]);
    access(); c.mov(rax, qword[r14 + rax + hle_os_mutex.tls_off]);
    access(); c.mov(ecx, dword[r14 + rax + hle_os_mutex.handle_off]);
    c.xor_(eax, eax);
    access();
    c.lock();
    if (hle_os_mutex.mutex_off != 0) c.cmpxchg(dword[r14 + rbx + hle_os_mutex.mutex_off], ecx);
    else c.cmpxchg(dword[r14 + rbx], ecx);
    c.jne(generic, CodeGenerator::T_NEAR);
    c.mov(qword[r15 + kStExclAddr], -1);
    if (!opts.hw_write_track) {
        Label wt_cold, wt_done;
        if (hle_os_mutex.mutex_off != 0) c.lea(rcx, ptr[rbx + hle_os_mutex.mutex_off]);
        else c.mov(rcx, rbx);
        c.shr(rcx, 12);
        c.mov(r9, qword[r15 + kStWtMap]);
        c.cmp(rcx, qword[r15 + kStWtPages]);
        c.jae(wt_done, CodeGenerator::T_AUTO);
        c.cmp(byte[r9 + rcx], 0);
        c.je(wt_cold, CodeGenerator::T_NEAR);
        c.L(wt_done);
        c.mov(rax, r13);
        c.ret();
        c.L(wt_cold);
        MarkDirtyPage(rcx, r9, rdx);
        c.mov(rax, r13);
        c.ret();
        return;
    }
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleMutexUnlock(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    hle_fast_entry_off = c.getSize();
    c.test(bl, 3);
    c.jnz(generic, CodeGenerator::T_NEAR);
    c.mov(rax, qword[r15 + (hle_os_mutex.use_tpidrro ? kStTpidrro : kStTpidr)]);
    access(); c.mov(rax, qword[r14 + rax + hle_os_mutex.tls_off]);
    access(); c.mov(eax, dword[r14 + rax + hle_os_mutex.handle_off]);
    c.test(eax, 0x40000000u);
    c.jnz(generic, CodeGenerator::T_NEAR);
    c.xor_(ecx, ecx);
    access();
    c.lock();
    if (hle_os_mutex.mutex_off != 0) c.cmpxchg(dword[r14 + rbx + hle_os_mutex.mutex_off], ecx);
    else c.cmpxchg(dword[r14 + rbx], ecx);
    c.jne(generic, CodeGenerator::T_NEAR);
    c.mov(qword[r15 + kStExclAddr], -1);
    if (!opts.hw_write_track) {
        Label wt_cold, wt_done;
        if (hle_os_mutex.mutex_off != 0) c.lea(rcx, ptr[rbx + hle_os_mutex.mutex_off]);
        else c.mov(rcx, rbx);
        c.shr(rcx, 12);
        c.mov(r9, qword[r15 + kStWtMap]);
        c.cmp(rcx, qword[r15 + kStWtPages]);
        c.jae(wt_done, CodeGenerator::T_AUTO);
        c.cmp(byte[r9 + rcx], 0);
        c.je(wt_cold, CodeGenerator::T_NEAR);
        c.L(wt_done);
        c.mov(rax, r13);
        c.ret();
        c.L(wt_cold);
        MarkDirtyPage(rcx, r9, rdx);
        c.mov(rax, r13);
        c.ret();
        return;
    }
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleTicksToNs(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    hle_fast_entry_off = c.getSize();
    for (u8 g = 0; g < hle_os_clock.num_got_checks; ++g) {
        const NxCpu::Aot::IrInterp::OsClockInfo::GotCheck& gc = hle_os_clock.got_checks[g];
        if (gc.addr <= UINT32_MAX) c.mov(eax, static_cast<u32>(gc.addr));
        else c.mov(rax, gc.addr);
        access(); c.mov(rax, qword[r14 + rax]);
        if (gc.expected <= UINT32_MAX) c.mov(ecx, static_cast<u32>(gc.expected));
        else c.mov(rcx, gc.expected);
        c.cmp(rax, rcx);
        c.jne(generic, CodeGenerator::T_NEAR);
    }
    c.mov(rax, hle_os_clock.ticks_in_x1 ? rbp : rbx);
    // Exact fast path for ticks in [-2^52, 2^52 - 1] (~7.4 years at 19.2 MHz):
    // ticks * 1000000000 / 19200000 == trunc((ticks * 625) / 12).
    c.mov(rcx, rax);
    c.sar(rcx, 52);
    c.inc(rcx);
    c.cmp(rcx, 1);
    c.ja(generic, CodeGenerator::T_NEAR);
    c.imul(rax, rax, 625);
    c.mov(rcx, 0x2AAAAAAAAAAAAAABull);
    c.imul(rcx);
    c.sar(rdx, 1);
    c.mov(rax, rdx);
    c.shr(rax, 63);
    c.add(rdx, rax);
    c.mov(rbx, rdx);
    c.mov(rax, r13);
    c.ret();
}

void OwnCompiler::EmitHleTickSeconds(Label& generic) {
    const auto access = [&] { RecordHleAccess(generic); };
    if (opts.preempt_check) {
        CompareHalt(c);
        c.jb(generic, CodeGenerator::T_NEAR);
    }
    if (!fn.needs_default_fpcr) {
        c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
        c.jnz(generic, CodeGenerator::T_NEAR);
    }
    for (u8 g = 0; g < hle_os_clock.num_got_checks; ++g) {
        const NxCpu::Aot::IrInterp::OsClockInfo::GotCheck& gc = hle_os_clock.got_checks[g];
        if (gc.addr <= UINT32_MAX) c.mov(eax, static_cast<u32>(gc.addr));
        else c.mov(rax, gc.addr);
        access(); c.mov(rax, qword[r14 + rax]);
        if (gc.expected <= UINT32_MAX) c.mov(ecx, static_cast<u32>(gc.expected));
        else c.mov(rcx, gc.expected);
        c.cmp(rax, rcx);
        c.jne(generic, CodeGenerator::T_NEAR);
    }
    const Reg64 ptr_reg = hle_os_clock.ticks_in_x1 ? rbp : rbx;
    access(); c.mov(rax, qword[r14 + ptr_reg]);
    c.mov(rcx, rax);
    c.sar(rcx, 52);
    c.inc(rcx);
    c.cmp(rcx, 1);
    c.ja(generic, CodeGenerator::T_NEAR);
    c.imul(rax, rax, 625);
    c.mov(rcx, 0x2AAAAAAAAAAAAAABull);
    c.imul(rcx);
    c.sar(rdx, 1);
    c.mov(rax, rdx);
    c.shr(rax, 63);
    c.add(rdx, rax);
    Label const_1e9;
    const Xmm q0 = Xmm(kGlobalXmmPins[0].second);
    c.vxorps(q0, q0, q0);
    c.vcvtsi2ss(q0, q0, rdx);
    c.vdivss(q0, q0, dword[rip + const_1e9]);
    c.mov(rax, r13);
    c.ret();
    c.align(4);
    c.L(const_1e9);
    c.dd(0x4E6E6B28u);  // 1.0e9f
}

std::string OwnCompiler::Run(size_t& entry_offset, size_t& code_size, u32& traps, u32& calls) {
    const size_t nb = fn.blocks.size();
    labels.resize(nb);
    after_poll.resize(nb);
    back_edge.assign(nb * 2, false);
    block_of_pc_index.assign(nb * 2, -1);
    bool has_tail_or_indirect = false;
    u32 total_guest_insts = 0;
    for (size_t k = 0; k < nb; ++k) {
        const BlockKind kind = static_cast<BlockKind>(fn.blocks[k].kind);
        total_guest_insts += fn.blocks[k].guest_insts;
        if (kind == BlockKind::Call || kind == BlockKind::CallIndirect || (host_entry && kind == BlockKind::TailCall)) {
            has_calls = true;
        }
        if (kind == BlockKind::TailCall || kind == BlockKind::IndirectJump) {
            has_tail_or_indirect = true;
        }
        for (int s = 0; s < 2; ++s) {
            block_of_pc_index[k * 2 + s] = BlockIndex(fn.blocks[k].succ[s]);
        }
    }
    ChoosePins();
    fma_fz0_used = false;
    if (!host_entry && !opts.fast_nan && fn.fpcr_zero_only && fn.needs_default_fpcr) {
        for (const InstRec& inst : fn.insts) {
            const Op op = static_cast<Op>(inst.opcode);
            if (op == Op::FPMulAdd32 || op == Op::FPMulAdd64 || op == Op::FPMulSub32 || op == Op::FPMulSub64 ||
                op == Op::FPVectorMulAdd32 || op == Op::FPVectorMulAdd64) {
                fma_fz0_used = true;
                break;
            }
        }
    }
    bool is_memmove = false;
    if (HleMemcpyEligible(is_memmove)) hle_kind = is_memmove ? HleKind::Memmove : HleKind::Memcpy;
    else if (HleMemsetEligible()) hle_kind = HleKind::Memset;
    else hle_kind = DetectExtraHle();
    FlowFlags();

    // Block order. Unreachable, non-loop Exit, SVC/exception/cache-op blocks, and multi-block
    // cold-only paths (cold-postdominated error/abort chains or blocks reachable only from cold blocks)
    // go to the cold tail so the hot code stays dense in I-cache/iTLB.
    std::vector<size_t> emit_order;
    emit_order.reserve(nb);
    std::vector<size_t> cold_blocks;
    bool any_loop_fn = false;
    std::vector<bool> cold_flag(nb, false);
    for (size_t bi = 0; bi < nb; ++bi) {
        any_loop_fn |= bi < blk_in_loop.size() && blk_in_loop[bi];
        if (bi == 0) continue;
        const BlockRec& b = fn.blocks[bi];
        if (bi < blk_reachable.size() && !blk_reachable[bi]) {
            cold_flag[bi] = true;
            continue;
        }
        const bool in_loop = bi < blk_in_loop.size() && blk_in_loop[bi];
        if ((b.cold || b.kind == static_cast<u32>(BlockKind::Exit)) && !in_loop) {
            cold_flag[bi] = true;
            continue;
        }
        for (u32 k = 0; k < b.num_insts; ++k) {
            const u16 op = fn.insts[b.first_inst + k].opcode;
            if (op == O(Op::A64ExceptionRaised) ||
                (!in_loop && (op == O(Op::A64CallSupervisor) || op == O(Op::A64DataCacheOperationRaised) ||
                              op == O(Op::A64InstructionCacheOperationRaised)))) {
                cold_flag[bi] = true;
                break;
            }
        }
    }
    // Propagate coldness across multi-block cold-only chains (non-loop blocks whose all reachable
    // predecessors are cold, or whose all outgoing edges lead strictly to cold blocks).
    if (nb > 2) {
        std::vector<std::vector<size_t>> preds(nb);
        for (size_t bi = 0; bi < nb; ++bi) {
            if (bi < blk_reachable.size() && !blk_reachable[bi]) continue;
            for (int s = 0; s < 2; ++s) {
                const int t = block_of_pc_index[bi * 2 + s];
                if (t >= 0) preds[static_cast<size_t>(t)].push_back(bi);
            }
            if (const std::map<u64, std::vector<u64>>::const_iterator it = fn.indirect_targets.find(fn.blocks[bi].end_pc); it != fn.indirect_targets.end()) {
                for (u64 tgt : it->second) {
                    const int t = BlockIndex(tgt);
                    if (t >= 0) preds[static_cast<size_t>(t)].push_back(bi);
                }
            }
        }
        bool changed = true;
        for (int iter = 0; changed && iter < 8; ++iter) {
            changed = false;
            for (size_t bi = 1; bi < nb; ++bi) {
                if (cold_flag[bi] || (bi < blk_in_loop.size() && blk_in_loop[bi])) continue;
                const BlockRec& b = fn.blocks[bi];
                if (!preds[bi].empty() &&
                    std::all_of(preds[bi].begin(), preds[bi].end(), [&](size_t p) { return cold_flag[p]; })) {
                    cold_flag[bi] = true;
                    changed = true;
                    continue;
                }
                const BlockKind bk = static_cast<BlockKind>(b.kind);
                if (bk == BlockKind::Jump || bk == BlockKind::Cond || bk == BlockKind::CheckBit) {
                    const int t0 = block_of_pc_index[bi * 2];
                    const int t1 = block_of_pc_index[bi * 2 + 1];
                    const bool c0 = t0 >= 0 && cold_flag[static_cast<size_t>(t0)];
                    const bool c1 = (bk == BlockKind::Jump) ? true : (t1 >= 0 && cold_flag[static_cast<size_t>(t1)]);
                    if (c0 && c1) {
                        cold_flag[bi] = true;
                        changed = true;
                    }
                }
            }
        }
    }
    std::map<u64, std::vector<size_t>> by_copy;
    for (size_t bi = 0; bi < nb; ++bi) {
        by_copy[CopyOf(fn.blocks[bi].pc)].push_back(bi);
    }
    const auto place = [&](const auto& self, u64 copy) -> void {
        const std::map<u64, std::vector<size_t>>::iterator group = by_copy.find(copy);
        if (group == by_copy.end()) return;
        const std::vector<size_t> members = std::move(group->second);
        by_copy.erase(group);
        for (size_t bi : members) {
            const BlockRec& b = fn.blocks[bi];
            (bi && cold_flag[bi] ? cold_blocks : emit_order).push_back(bi);
            for (u64 next : b.succ) {
                if (next && CopyOf(next) != copy) self(self, CopyOf(next));
            }
        }
    };
    place(place, 0);
    while (!by_copy.empty()) place(place, by_copy.begin()->first);
    const size_t hot_block_count = emit_order.size();
    emit_order.insert(emit_order.end(), cold_blocks.begin(), cold_blocks.end());
    next_emitted_block.assign(nb, -1);
    for (size_t idx = 0; idx + 1 < emit_order.size(); ++idx) {
        next_emitted_block[emit_order[idx]] = static_cast<int>(emit_order[idx + 1]);
    }

    // Dual fast AOT->AOT entry: finite acyclic leaf functions keep the standard entry halt poll
    // for dispatcher/BLR/host callers, while direct BL slots enter right after it with zero overhead.
    // Inline FPCR guards fall straight through into the body instead of taking a backward tail jump.
    const bool has_hle_early = hle_kind != HleKind::None;
    const bool inline_fpcr = !host_entry && fn.needs_default_fpcr && !has_hle_early;
    const bool can_fast_entry = !host_entry && opts.preempt_check && !has_calls && !any_loop_fn &&
                                !has_tail_or_indirect && !has_hle_early &&
                                !(0 < is_loop_header.size() && is_loop_header[0]) &&
                                fn.byte_loop == ByteLoop::None && total_guest_insts <= 192 && !fn.blocks.empty();

    // Inline prologue at offset 0 for guest functions (avoids `jmp labels[0]` on every call).
    // If zero_frame ends up true, entry_offset skips the 7-byte `sub rsp, imm32`.
    Label fn_entry_nosub;
    size_t nosub_off = 0;
    size_t std_entry_nosub_off = 0;
    size_t fast_entry_off = 0;
    size_t labels0_off = 0;
    if (!host_entry) {
        c.L(fn_entry);
        sub_rsp_patches.push_back(c.getSize());
        c.sub(rsp, 0x12345678);  // 7 bytes: 48 81 EC <imm32>
        c.L(fn_entry_nosub);
        nosub_off = c.getSize();
        if (can_fast_entry) {
            c.align(16);
            std_entry_nosub_off = c.getSize();
            Label preempt_entry_cold;
            CompareHalt(c);
            c.jb(preempt_entry_cold, CodeGenerator::T_NEAR);
            const u64 entry_pc = fn.blocks[0].pc;
            deferred.push_back([this, preempt_entry_cold, entry_pc]() mutable {
                c.L(preempt_entry_cold);
                c.mov(rax, entry_pc);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitPreempt);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
            fast_entry_off = c.getSize();
        }
        if (inline_fpcr) {
            if (!can_fast_entry) {
                c.align(16);
                nosub_off = c.getSize();
            }
            Label fpcr_entry_cold;
            if (fma_fz0_used) {
                c.cmp(dword[r15 + offsetof(AotGuestState, fpcr)], 0);
            } else {
                c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
            }
            c.jnz(fpcr_entry_cold, CodeGenerator::T_NEAR);
            const u64 entry_pc = fn.entry;
            deferred.push_back([this, fpcr_entry_cold, entry_pc]() mutable {
                c.L(fpcr_entry_cold);
                c.mov(rax, entry_pc);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitFpcr);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
        }
        if (needs_entry_prologue) {
            LoadLocalPins();
            if (use_self_entry) {
                c.jmp(labels[0], CodeGenerator::T_AUTO);
                c.align(16);
                c.L(fn_self_entry);
                sub_rsp_patches.push_back(c.getSize());
                c.sub(rsp, 0x12345678);
            }
        } else if (!can_fast_entry && !inline_fpcr) {
            c.align(16);  // keep labels[0] 16-byte aligned for zero_frame entry
        }
        labels0_off = c.getSize();
    }

    for (size_t emit_idx = 0; emit_idx < emit_order.size(); ++emit_idx) {
        const size_t bi = emit_order[emit_idx];
        if (!error.empty()) {
            break;
        }
        if (emit_idx == hot_block_count && !cold_blocks.empty()) {
            c.align(16);  // separate cold tail from hot code region
        }
        const BlockRec& b = fn.blocks[bi];
        ActivateRegion(BlockRegion(bi));
        PrepareBlock(bi);
        if (!error.empty()) {
            break;
        }
        if (bi > 0 && bi < is_loop_header.size() && is_loop_header[bi]) {
            c.align(32);  // 16 costs up to 34 % when the loop starts late in a cache line
        }
        const bool header = bi < is_loop_header.size() && is_loop_header[bi];
        if (opts.preempt_check && ((bi == 0 && !can_fast_entry) || header)) {
            // The entry is polled here. A loop is polled by its latches, which rarely enter it by its label
            Label preempt_cold;
            if (bi == 0) {
                c.L(labels[bi]);
                CompareHalt(c);
                c.jb(preempt_cold, CodeGenerator::T_NEAR);
            }
            const u64 block_pc = GuestPc(b.pc);
            deferred.push_back([this, preempt_cold, block_pc, bi]() mutable {
                if (bi) {
                    c.L(labels[bi]);
                    CompareHalt(c);
                    c.jae(after_poll[bi], CodeGenerator::T_NEAR);
                }
                c.L(preempt_cold);
                const int r_snap = BlockRegion(bi);
                if (RegionHasLocalPins(r_snap)) {
                    FlushRegionToGlobalAbi(r_snap, may_def_in[bi], q_may_def_in[bi]);
                }
                if (const HiddenMonitor m = fn.blocks[bi].monitor; m.bytes) {
                    const auto store = [&](int offset, int g) {
                        const int h = GlobalGprHost(g);
                        if (h < 0) c.mov(rax, qword[r15 + GprOffset(g)]);
                        c.mov(qword[r15 + offset], h < 0 ? rax : R(h));
                    };
                    store(kStExclAddr, m.address);
                    store(kStExclValue, m.value);
                    c.mov(dword[r15 + kStExclSize], ReservationSize(m.bytes));
                }
                c.mov(rax, block_pc);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitPreempt);
                c.xor_(eax, eax);
                c.jmp(epi_raw, CodeGenerator::T_NEAR);
            });
        } else {
            c.L(labels[bi]);
        }
        c.L(after_poll[bi]);
        static const Xbyak::util::Cpu cpu;
        if (!bi && !host_entry && fn.byte_loop != ByteLoop::None && !HasLocalPins() &&
            cpu.has(Xbyak::util::Cpu::tAVX2)) EmitByteLoop(fn.byte_loop);
        bool open = true;
        cur_block_pc = b.pc;
        for (u32 k = 0; k < b.num_insts && error.empty(); ++k) {
            BeginAccess(fn.insts[b.first_inst + k], k);
            // The flags of these operations reach the end of the block
            const s32 flags_op = sink_jump_nzcv ? sink_jump_op : term_flags_live && LoopPollEdge(bi) >= 0 ? fuse_term_src : -1;
            const u32 g = b.first_inst + k;
            const FloatTrap trap = opts.FloatTraps() ? FloatTrapOf(I(g)) : FloatTrap::None;
            const bool tested = trap != FloatTrap::None && FloatChecked(g) && (!skip_inst[k] || trap == FloatTrap::Compare);
            if (tested) EmitFloatTest(g);
            if (flags_op == static_cast<s32>(g)) BeginLoopPoll();
            const size_t begin = c.getSize();
            if (!LowerInst(g)) {
                open = false;
                break;
            }
            if (trap == FloatTrap::Operands || trap == FloatTrap::Convert ||
                (trap == FloatTrap::Compare && (I(g).type & kU128) != 0)) RecordFloat(g, begin);
            if (tested && trap != FloatTrap::Compare) EmitFloatTestEnd();
            FinishNanCheck(b.first_inst + k);
        }
        if (open && error.empty()) {
            Terminal(bi);
        }
    }
    ActivateRegion(0);
    if (!error.empty()) {
        return error;
    }

    zero_frame = !host_entry && !has_calls && max_slots == 0;
    for (std::function<void()>& d : deferred) {
        d();
    }
    // They hold the addresses of blocks and cold paths: a loop header has its label among the latter
    for (std::function<void()>& table : jump_tables) {
        table();
    }
    if (!error.empty()) {
        return error;
    }
    if (has_calls) {
        c.L(return_mismatch);
        c.test(rax, rax);
        c.jz(epi_raw, CodeGenerator::T_NEAR); // propagate the callee's exit unchanged
        c.mov(qword[r15 + kStPC], rax);
        SetExit(AotExitReturnMismatch);
        c.xor_(eax, eax);
        c.jmp(epi_raw, CodeGenerator::T_NEAR);
    }
    if (needs_indirect_miss) {
        c.L(indirect_miss);
        c.mov(qword[r15 + kStPC], rdx);
        SetExit(AotExitIndirect);
        c.xor_(eax, eax);
        c.jmp(epi_raw, CodeGenerator::T_NEAR);
    }
    if (wt_cold_count >= 2) {
        c.L(wt_mark_thunk);
        c.push(rdx);
        MarkDirtyPage(rax, rcx, rdx);
        c.pop(rdx);
        c.ret();
    }
    for (const bool wide : {false, true}) {
        if (needs_nan_lanes[wide]) EmitNanLanesThunk(wide);
    }
    if (needs_nan_fma) EmitNanFmaThunk();
    if (fp_cold_count >= 2) {
        c.L(cold_save_thunk);
        for (int k = 0; k < 7; ++k) {
            c.mov(qword[rsp + 8 + kGprSave + 8 * k], R(kVolatileGpr[k]));
        }
        for (int r = 0; r < 6; ++r) {
            c.vmovups(ptr[rsp + 8 + kXmmSave + 16 * r], X(r));
        }
        SaveEvexPins(8);
        c.ret();
        c.L(cold_restore_thunk);
        for (int k = 0; k < 7; ++k) {
            c.mov(R(kVolatileGpr[k]), qword[rsp + 8 + kGprSave + 8 * k]);
        }
        for (int r = 0; r < 6; ++r) {
            c.vmovups(X(r), ptr[rsp + 8 + kXmmSave + 16 * r]);
        }
        RestoreEvexPins(8);
        c.ret();
    }

    if (zero_frame) {
        // Zero-frame leaf function: entry skips placeholder `sub rsp` (directly at LoadLocalPins or labels[0]),
        // and every normal Return executes `ret` inline without a stack frame adjustment.
        c.L(epi);
        if (HasLocalPins() && !per_exit_flush) {
            FlushLocalPins();
        }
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
        if (can_fast_entry) {
            entry_offset = std_entry_nosub_off;
            fast_entry_offset = fast_entry_off;
        } else {
            entry_offset = (needs_entry_prologue || inline_fpcr) ? nosub_off : labels0_off;
            fast_entry_offset = entry_offset;
        }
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
        fast_entry_offset = 0;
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
        // Eight pushes preserve the incoming 8-byte stack misalignment.
        const int frame = xsave_off + 16 * 10 + 8;  // xmm6..xmm15 and alignment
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
    Label& guest_entry = zero_frame ? (needs_entry_prologue ? fn_entry_nosub : labels[0]) : fn_entry;
    const bool has_hle = hle_kind != HleKind::None;
    if (has_hle) {
        c.align(16);
        c.L(hle_entry);
        const size_t hle_off = c.getSize();
        switch (hle_kind) {
        case HleKind::Memcpy: EmitHleMemcpy(guest_entry, false); break;
        case HleKind::Memmove: EmitHleMemcpy(guest_entry, true); break;
        case HleKind::Memset: EmitHleMemset(guest_entry); break;
        case HleKind::Strlen: EmitHleStrlen(guest_entry); break;
        case HleKind::Strnlen: EmitHleStrnlen(guest_entry); break;
        case HleKind::Strchr: EmitHleStrchr(guest_entry); break;
        case HleKind::Memchr: EmitHleMemchr(guest_entry); break;
        case HleKind::MemcmpU32: EmitHleMemcmp(guest_entry, false); break;
        case HleKind::MemcmpS64: EmitHleMemcmp(guest_entry, true); break;
        case HleKind::StrcmpU32: EmitHleStrcmp(guest_entry, false); break;
        case HleKind::StrcmpS64: EmitHleStrcmp(guest_entry, true); break;
        case HleKind::StrncmpU32: EmitHleStrncmp(guest_entry, false); break;
        case HleKind::StrncmpS64: EmitHleStrncmp(guest_entry, true); break;
        case HleKind::Crc32IeeeDataLen:
        case HleKind::Crc32IeeeInitDataLen:
        case HleKind::Crc32IeeeRawInitDataLen:
        case HleKind::Crc32IeeeDataLenInit:
        case HleKind::Crc32IeeeDataLenRawInit:
        case HleKind::Crc32cDataLen:
        case HleKind::Crc32cInitDataLen:
        case HleKind::Crc32cRawInitDataLen:
        case HleKind::Crc32cDataLenInit:
        case HleKind::Crc32cDataLenRawInit:
            EmitHleCrc32(guest_entry, hle_kind);
            break;
        case HleKind::Lz4DecompressSafe:
            EmitHleLz4(guest_entry);
            break;
        case HleKind::OsMutexLock:
            EmitHleMutexLock(guest_entry);
            break;
        case HleKind::OsMutexUnlock:
            EmitHleMutexUnlock(guest_entry);
            break;
        case HleKind::OsTicksToNs:
            EmitHleTicksToNs(guest_entry);
            break;
        case HleKind::OsTickSeconds:
            EmitHleTickSeconds(guest_entry);
            break;
        default:
            EmitHleMath(guest_entry, hle_kind);
            break;
        }
        entry_offset = hle_off;
        fast_entry_offset = hle_fast_entry_off ? hle_fast_entry_off : hle_off;
    }
    if (!host_entry && fn.needs_default_fpcr && has_hle) {
        // Every external entry, including slot/indirect calls, passes this guard.
        // Supports FPCR = 0 (and FPCR = FZ unless FPCR==0 FMA chaining is active); unwind to Dynarmic otherwise.
        c.align(16);
        entry_offset = c.getSize();
        fast_entry_offset = entry_offset;
        if (fma_fz0_used) {
            c.cmp(dword[r15 + offsetof(AotGuestState, fpcr)], 0);
        } else {
            c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
        }
        c.jz(has_hle ? hle_entry : guest_entry, CodeGenerator::T_NEAR);
        c.mov(rax, fn.entry);
        c.mov(qword[r15 + kStPC], rax);
        SetExit(AotExitFpcr);
        c.xor_(eax, eax);
        c.ret();
    }
    // A cold entry adapter supplies the block address in RAX and guest PC
    // in RCX. Group resume sites by pin region so each region gets a prologue
    // matching its exact host register layout.
    // The guest ABI reserves RAX as scratch throughout ReloadRegionFromGlobalAbi.
    if (!host_entry && (opts.ToIrOptionFlags() & IrOptResumeEntries)) {
        std::vector<bool> candidate = is_loop_header;
        candidate.resize(nb);
        for (size_t bi = 0; bi < nb; ++bi) {
            const BlockKind kind = static_cast<BlockKind>(fn.blocks[bi].kind);
            const int next = block_of_pc_index[2 * bi];
            if ((kind == BlockKind::Call || kind == BlockKind::CallIndirect) && next > 0) candidate[next] = true;
            // After an SVC: the block exits to the kernel, and the core comes back at its end
            if (kind == BlockKind::Jump && next > 0 && fn.blocks[bi].num_insts != 0) {
                const BlockRec& b = fn.blocks[bi];
                for (u32 k = 0; k < b.num_insts; ++k) {
                    if (fn.insts[b.first_inst + k].opcode == O(Op::A64CallSupervisor)) {
                        candidate[next] = true;
                        break;
                    }
                }
            }
        }
        const size_t nreg = std::max<size_t>(1, regions.size());
        std::vector<std::vector<size_t>> region_resumes(nreg);
        for (size_t bi = 1; bi < nb; ++bi) {
            const BlockRec& b = fn.blocks[bi];
            // A block the entry cannot reach (a branch folded to a constant, the other way in a
            // linked continuation) has no may-def facts: its calls would not store the pins it writes.
            // The core comes back by the address, where the function itself continues
            if (CopyOf(b.pc) || !candidate[bi] || !b.independent_inputs || !b.guest_insts ||
                b.kind == static_cast<u32>(BlockKind::Exit) || bi >= blk_reachable.size() || !blk_reachable[bi]) continue;
            region_resumes[static_cast<size_t>(BlockRegion(bi))].push_back(bi);
        }
        Label resume_halt, resume_fpcr;
        bool any_resume = false;
        for (size_t r = 0; r < nreg; ++r) {
            if (region_resumes[r].empty()) continue;
            any_resume = true;
            u32 resume_live = 0;
            u32 resume_q_live = 0;
            const u32 prologue = static_cast<u32>(c.getSize());
            for (size_t bi : region_resumes[r]) {
                resume_live |= gpr_live_in[bi];
                resume_q_live |= q_live_in[bi];
                resumes.push_back({static_cast<u32>(labels[bi].getAddress() - buf_ptr), prologue, fn.blocks[bi].pc});
            }
            CompareHalt(c);
            c.jb(resume_halt, CodeGenerator::T_NEAR);
            if (fn.needs_default_fpcr) {
                if (fma_fz0_used) {
                    c.cmp(dword[r15 + offsetof(AotGuestState, fpcr)], 0);
                } else {
                    c.test(dword[r15 + offsetof(AotGuestState, fpcr)], ~0x01000000u);
                }
                c.jne(resume_fpcr, CodeGenerator::T_NEAR);
            }
            if (!zero_frame) c.sub(rsp, static_cast<u32>(8 + 16 * max_slots));
            if (RegionHasLocalPins(static_cast<int>(r))) {
                ReloadRegionFromGlobalAbi(static_cast<int>(r),
                                          (r == 0 && CallLiveness() && has_calls) ? resume_live : ~0u,
                                          (r == 0 && CallLiveness() && has_calls) ? resume_q_live : ~0u);
            }
            c.jmp(rax);
        }
        if (any_resume) {
            const auto stop = [&](Label& label, AotExitReason reason) {
                c.L(label);
                c.mov(qword[r15 + kStPC], rcx);
                SetExit(reason);
                c.xor_(eax, eax);
                c.ret();
            };
            stop(resume_halt, AotExitPreempt);
            if (fn.needs_default_fpcr) stop(resume_fpcr, AotExitFpcr);
        }
    }
    if (needs_fma_const32 || needs_fma_const64 || needs_fp_sign32 || needs_fp_sign64 ||
        needs_fp_sabs32 || needs_fp_sabs64 || needs_fp_sneg32 || needs_fp_sneg64 ||
        needs_rsqrt_vec32 || needs_recip_vec32) {
        c.align(16);
        if (needs_fma_const32) {
            c.L(const_fma_abs32);
            for (int k = 0; k < 4; ++k) c.dd(0x7FFFFFFFu);
            c.L(const_fma_min32);
            for (int k = 0; k < 4; ++k) c.dd(0x00800000u);
        }
        if (needs_fma_const64) {
            c.L(const_fma_abs64);
            c.dq(0x7FFFFFFFFFFFFFFFull);
            c.dq(0x7FFFFFFFFFFFFFFFull);
            c.L(const_fma_min64);
            c.dq(0x0010000000000000ull);
            c.dq(0x0010000000000000ull);
        }
        if (needs_fp_sign32) {
            c.L(const_fp_sign32);
            for (int k = 0; k < 4; ++k) c.dd(0x80000000u);
        }
        if (needs_fp_sign64) {
            c.L(const_fp_sign64);
            c.dq(0x8000000000000000ull);
            c.dq(0x8000000000000000ull);
        }
        if (needs_fp_sabs32) {
            c.L(const_fp_sabs32);
            c.dd(0x7FFFFFFFu); c.dd(0u); c.dd(0u); c.dd(0u);
        }
        if (needs_fp_sabs64) {
            c.L(const_fp_sabs64);
            c.dq(0x7FFFFFFFFFFFFFFFull); c.dq(0ull);
        }
        if (needs_fp_sneg32) {
            c.L(const_fp_sneg32);
            c.dd(0x80000000u); c.dd(0u); c.dd(0u); c.dd(0u);
        }
        if (needs_fp_sneg64) {
            c.L(const_fp_sneg64);
            c.dq(0x8000000000000000ull); c.dq(0ull);
        }
        if (needs_rsqrt_vec32 || needs_recip_vec32) {
            c.L(const_est_min32);
            for (int k = 0; k < 4; ++k) c.dd(0x00800000u);
            c.L(const_est_mask32);
            for (int k = 0; k < 4; ++k) c.dd(0xFFFF8000u);
            c.L(const_est_half32);
            for (int k = 0; k < 4; ++k) c.dd(0x00004000u);
            c.L(const_est_one32);
            for (int k = 0; k < 4; ++k) c.dd(0x3F800000u);
            if (needs_rsqrt_vec32) {
                c.L(const_est_max32);
                for (int k = 0; k < 4; ++k) c.dd(0x7F7FFFFFu);
                c.L(const_est_bit15);
                for (int k = 0; k < 4; ++k) c.dd(0x00008000u);
            }
            if (needs_recip_vec32) {
                c.L(const_est_exp32);
                for (int k = 0; k < 4; ++k) c.dd(0x7F800000u);
                c.L(const_est_rmax32);
                for (int k = 0; k < 4; ++k) c.dd(0x7E000000u);
            }
        }
    }
    if (!vector_constants.empty()) c.align(16);
    for (auto& [value, label] : vector_constants) {
        c.L(label);
        c.dq(value);
        c.dq(value);
    }
    if (!scalar_constants.empty()) c.align(16);
    for (auto& [value, label] : scalar_constants) {
        c.L(label);
        c.dq(value);
        c.dq(0);
    }
    if (!float_constants.empty()) c.align(8);
    for (auto& [value, label] : float_constants) {
        c.L(label);
        c.dq(value);
    }
    // Build exact callee register/clobber summary for leaf functions and transitive direct-call trees.
    out_summary = AotCalleeSummary{};
    if (!host_entry && !has_tail_or_indirect && hle_kind == HleKind::None && fn.byte_loop == ByteLoop::None) {
        bool ok_summary = true;
        u32 gr = 0, gw = 0, qr = 0, qw = 0;
        uint16_t call_hg = 0, call_hx = 0;
        for (size_t bi = 0; bi < nb && ok_summary; ++bi) {
            if (bi < blk_reachable.size() && !blk_reachable[bi]) continue;
            const BlockKind bk = static_cast<BlockKind>(fn.blocks[bi].kind);
            if (bk == BlockKind::Call) {
                const AotCalleeSummary* cs = QueryCalleeSummary(fn.blocks[bi].call_target);
                if (!cs) {
                    ok_summary = false;
                    break;
                }
                gr |= cs->gpr_read;
                gw |= cs->gpr_written;
                qr |= cs->q_read;
                qw |= cs->q_written;
                call_hg |= cs->host_gpr_clobbered;
                call_hx |= cs->host_xmm_clobbered;
            } else if (bk != BlockKind::Jump && bk != BlockKind::Cond && bk != BlockKind::CheckBit &&
                       bk != BlockKind::Return) {
                ok_summary = false;
                break;
            }
        }
        for (const InstRec& inst : fn.insts) {
            if (!ok_summary) break;
            const u16 op = inst.opcode;
            if (MayStop(op) || op == O(Op::A64SetFPCR) || op == O(Op::A64SetFPSR)) {
                ok_summary = false;
                break;
            }
            const int g = GuestGprOf(inst);
            if (g >= 0 && g < 32) {
                if (IsGuestWrite(inst)) gw |= 1u << g;
                else gr |= 1u << g;
            }
            const int q = GuestQOf(inst);
            if (q >= 0 && q < 32) {
                if (IsGuestWrite(inst)) qw |= 1u << q;
                else qr |= 1u << q;
            }
        }
        if (ok_summary) {
            uint16_t hg = static_cast<uint16_t>(used_host_gpr_mask | call_hg | 0x0007u);
            uint16_t hx = static_cast<uint16_t>(used_host_xmm_mask | call_hx);
            if (used_cpp_call) {
                hg |= 0x0F07u;  // Win64 volatile GPRs: rax, rcx, rdx, r8..r11
                hx |= 0x003Fu;  // Win64 volatile XMMs: xmm0..xmm5
            }
            for (const LocalGprPin& p : local_gpr_pins) hg |= static_cast<uint16_t>(1u << p.host);
            for (const LocalQPin& p : local_q_pins) hx |= static_cast<uint16_t>(1u << p.host);
            for (const BorrowedScratchXmm& b : borrowed_scratch_xmms) hx |= static_cast<uint16_t>(1u << b.host);
            for (const XmmGprPin& p : xmm_gpr_pins) {
                if (p.host_xmm < 16) hx |= static_cast<uint16_t>(1u << p.host_xmm);
            }
            if (wt_map_reg >= 0) hg |= static_cast<uint16_t>(1u << wt_map_reg);
            for (const PinRegion& reg : regions) {
                for (int h = 0; h < 16; ++h) {
                    if (reg.host_gpr_guest[h] >= 0 && GlobalGprHost(reg.host_gpr_guest[h]) != h) hg |= static_cast<uint16_t>(1u << h);
                    if (reg.host_xmm_guest[h] >= 0 && GlobalQHost(reg.host_xmm_guest[h]) != h) hx |= static_cast<uint16_t>(1u << h);
                }
            }
            for (const auto& [g, h] : kGlobalGprPins) {
                if (gw & (1u << g)) hg |= static_cast<uint16_t>(1u << h);
            }
            if (PinX8() && (gw & (1u << 8))) hg |= static_cast<uint16_t>(1u << 11);
            for (const auto& [q, h] : kGlobalXmmPins) {
                if (qw & (1u << q)) hx |= static_cast<uint16_t>(1u << h);
            }
            const bool any_loop_block = std::any_of(blk_in_loop.begin(), blk_in_loop.end(), [](bool v) { return v; });
            const bool no_fault = !has_calls && !fn.needs_default_fpcr && zero_frame && can_fast_entry &&
                                  trap_records.empty() && !any_loop_block && !(gw & (1u << 30));
            out_summary.gpr_read = gr;
            out_summary.gpr_written = gw;
            out_summary.q_read = qr;
            out_summary.q_written = qw;
            out_summary.host_gpr_clobbered = hg;
            out_summary.host_xmm_clobbered = hx;
            out_summary.flags = AotCalleeSummary::kValid | (no_fault ? AotCalleeSummary::kNoFault : 0);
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

std::string CompileFunctionX64(FunctionIR src, const AotCompilerOptions& opts, CompiledBlob& out, bool host_entry,
                               const CodeBlockReader& read_ro, const AccessChecks* checks,
                               const CalleeSummaryLookup* summaries) {
    // Xbyak writes only the emitted prefix. Reuse the workspace across jobs on this worker.
    struct alignas(64) CacheLine { u8 bytes[64]; };
    static thread_local std::vector<CacheLine> lines((4u << 20) / sizeof(CacheLine));
    const std::span<u8> buffer(lines.front().bytes, lines.size() * sizeof(CacheLine));
    size_t entry = 0, fast_entry = 0, size = 0;
    u32 traps = 0, calls = 0;
    u8 hle_kind = 0;
    std::vector<RelocRec> relocs;
    std::vector<NxCpu::Aot::Fault::Site> trap_list;
    try {
        const FunctionIR opt = host_entry ? std::move(src)
                                          : OptimizeFunctionIR(std::move(src), opts.aapcs_abi, opts.preempt_check);
        for (const bool spare_scratch : {false, true}) {
            OwnCompiler oc(opt, buffer.data(), buffer.size(), opts, host_entry, read_ro ? &read_ro : nullptr, checks, summaries);
            if (spare_scratch) oc.SpareScratch();
            std::string err = oc.Run(entry, size, traps, calls);
            if (err == OwnCompiler::kOutOfRegisters && !spare_scratch) continue;  // too many pins for one instruction
            if (!err.empty()) {
                return err;
            }
            fast_entry = host_entry ? entry : oc.fast_entry_offset;
            hle_kind = static_cast<u8>(oc.hle_kind);
            out.resumes = std::move(oc.resumes);
            out.summary = oc.out_summary;
            out.summary_deps = std::move(oc.summary_deps);
            out.missing_summary_callees = std::move(oc.missing_summary_callees);
            relocs = oc.TakeSlotRelocs();
            trap_list = oc.TakeTrapSites();
            break;
        }
    } catch (const std::exception& e) {
        return std::string("xbyak: ") + e.what();
    }
    out.code.assign(buffer.data(), buffer.data() + size);
    out.relocs = std::move(relocs);
    out.traps = std::move(trap_list);
    out.entry_offset = static_cast<u32>(entry);
    out.fast_entry_offset = static_cast<u32>(fast_entry);
    out.trap_sites = traps;
    out.call_sites = calls;
    out.hle_memcpy = hle_kind != 0;
    out.hle_kind = hle_kind;
    return {};
}

bool EmitHostEntryTrampoline(std::vector<u8>& out_code, bool run_until_exit, bool pin_x8, bool float_traps) {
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
        // The host value goes to the guest state: emulator code called from guest code runs with it.
#ifdef _WIN32
        constexpr int kGuestMxcsrOff = 164;
#else
        c.sub(rsp, 16);
        constexpr int kGuestMxcsrOff = 4;
#endif
        c.vstmxcsr(dword[r15 + offsetof(AotGuestState, host_mxcsr)]);
        const u32 invalid = float_traps ? NxCpu::Aot::Fault::kMxcsrInvalidMask : 0;  // unmasked
        c.mov(ecx, 0x1F80u & ~invalid);
        c.mov(edx, 0x9FC0u & ~invalid);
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
        CompareHalt(c);
        c.jb(done, CodeGenerator::T_NEAR);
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
        // Accumulate guest MXCSR sticky exception flags into AotGuestState::fpsr
        // (matching Dynarmic A64JitState::GetFpsr: IE->IOC, ZE/OE/UE/PE->DZC/OFC/UFC/IXC).
        c.vstmxcsr(dword[rsp + kGuestMxcsrOff]);
        c.mov(ecx, dword[rsp + kGuestMxcsrOff]);
        c.mov(edx, ecx);
        c.and_(ecx, 0x01u);
        c.and_(edx, 0x3Cu);
        c.shr(edx, 1);
        c.or_(ecx, edx);
        c.or_(dword[r15 + offsetof(AotGuestState, fpsr)], ecx);
        c.vldmxcsr(dword[r15 + offsetof(AotGuestState, host_mxcsr)]);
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

// Called right before an access whose page the GPU holds. Redoes that access, which starts at the
// return address, through the memory system as its fault would, and returns after it.
bool EmitCheckedAccessThunk(std::vector<u8>& out_code, CheckedAccessFn redo) {
    using NxCpu::Aot::Fault::PortableContext;
    u8 buf[1024]{};
    try {
        CodeGenerator c(sizeof(buf), buf);
        constexpr int kXmm = offsetof(PortableContext, Xmm0);
        constexpr int kFrame = sizeof(PortableContext);
        static_assert(kFrame % 16 == 0 && kXmm % 16 == 0);
        c.pushfq();
        c.sub(rsp, kFrame);
        for (int r = 0; r < 16; ++r) {
            c.mov(ptr[rsp + 8 * r], Reg64(r));
            c.vmovups(ptr[rsp + kXmm + 16 * r], Xmm(r));
        }
        c.mov(rax, ptr[rsp + kFrame]);
        c.mov(ptr[rsp + offsetof(PortableContext, EFlags)], rax);
        c.mov(rax, ptr[rsp + kFrame + 8]);
        c.mov(ptr[rsp + offsetof(PortableContext, Rip)], rax);
        c.mov(rbp, rsp);
        c.and_(rsp, -16);
        // The access goes through C++ that may copy memory with these registers
        const bool evex = HostHasEvexXmm();
        if (evex) {
            c.sub(rsp, kEvexSaveSize);
            for (int r = 0; r < 8; ++r) c.vmovaps(ptr[rsp + 16 * r], Xmm(16 + r));
        }
#ifdef _WIN32
        c.sub(rsp, 32);
        c.mov(rcx, rbp);
#else
        c.mov(rdi, rbp);
#endif
        c.mov(rax, reinterpret_cast<uint64_t>(redo));
        c.call(rax);
#ifdef _WIN32
        c.add(rsp, 32);
#endif
        if (evex) {
            for (int r = 0; r < 8; ++r) c.vmovaps(Xmm(16 + r), ptr[rsp + 16 * r]);
        }
        c.mov(rsp, rbp);
        c.mov(rax, ptr[rsp + offsetof(PortableContext, Rip)]);
        c.mov(ptr[rsp + kFrame + 8], rax);
        c.mov(rax, ptr[rsp + offsetof(PortableContext, EFlags)]);
        c.mov(ptr[rsp + kFrame], rax);
        for (int r = 0; r < 16; ++r) {
            c.vmovups(Xmm(r), ptr[rsp + kXmm + 16 * r]);
            if (r != 4) c.mov(Reg64(r), ptr[rsp + 8 * r]);
        }
        c.add(rsp, kFrame);
        c.popfq();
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
std::string CompileFunctionX64(FunctionIR, const AotCompilerOptions&, CompiledBlob&, bool, const CodeBlockReader&, const AccessChecks*, const CalleeSummaryLookup*) { return "x86-64 host required"; }
bool EmitHostEntryTrampoline(std::vector<u8>&, bool, bool, bool) { return false; }
bool EmitMissingTargetStub(u64, std::vector<u8>&) { return false; }
bool EmitCheckedAccessThunk(std::vector<u8>&, CheckedAccessFn) { return false; }
}
#endif
