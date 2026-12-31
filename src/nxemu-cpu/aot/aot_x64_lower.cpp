// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Per-instruction IR -> x86-64 lowering (ALU, memory, SIMD, FP, crypto, system).
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

namespace NxCpu::Aot::Internal::X64 {

bool OwnCompiler::LowerInst(u32 g) {
    InstRec swapped;
    swap_args = !skip_inst[Pos(g)] && SwapsOperands(g);
    if (swap_args) {
        swapped = I(g);
        std::swap(swapped.args[0], swapped.args[1]);
    }
    const InstRec& i = swap_args ? swapped : I(g);
    const u16 o = i.opcode;
    const bool w = (i.type & kU64) != 0;
    mw |= WrittenBit(i);
    locked_gpr = locked_xmm = 0;
    const auto r32 = [](const Reg64& r) { return r.cvt32(); };

    if (mask_reg >= 0 && !skip_inst[Pos(g)] && !KeepsMask(o)) DropMask();
    if (skip_inst[Pos(g)]) {
        for (int a = 0; a < i.nargs; ++a) {
            if (i.args[a].kind == 1) {
                const u32 v = Ref(i, a);
                if (v >= base && v - base < loc.size() && last[v - base] <= Pos(g) && L(v).defined) {
                    FreeValue(v);
                }
            }
        }
        return true;
    }

    switch (static_cast<Op>(o)) {
    case Op::Void: case Op::Identity: case Op::A64SetPC: case Op::A64SetCheckBit: case Op::PushRSB:
        break;
    case Op::GetNZCVFromOp: case Op::GetCarryFromOp: case Op::GetOverflowFromOp:
        break;  // computed at the op
    // ---- guest state
    case Op::A64GetX: case Op::A64GetW: case Op::A64GetSP: {
        const int gg = GuestGprOf(i);
        if (gpr_pin[gg] >= 0) {
            if (alias_ok[Pos(g)]) {
                Alias(g, gpr_pin[gg], false);
            } else {
                const Reg64 d = DefGpr(g);
                c.mov(d, R(gpr_pin[gg]));
            }
        } else if (gpr_xmm_pin[gg] >= 0) {
            const Xmm px = X(gpr_xmm_pin[gg]);
            const u8 lane = static_cast<u8>(gpr_xmm_lane[gg]);
            if (o == O(Op::A64GetX)) {
                if (alias_ok[Pos(g)]) {
                    Alias(g, gpr_xmm_pin[gg], true, lane);
                } else if (lane == 0 && xmm_class[Pos(g)]) {
                    const Xmm d = DefXmm(g);
                    c.vmovq(d, px);
                } else {
                    const Reg64 d = DefGpr(g);
                    lane == 1 ? c.vpextrq(d, px, 1) : c.vmovq(d, px);
                }
            } else {
                const Reg64 d = DefGpr(g);
                lane == 1 ? c.vpextrd(d.cvt32(), px, 2) : c.vmovd(d.cvt32(), px);
            }
        } else if (direct_pin_gpr[Pos(g)] >= 0) {
            const Reg64 d = R(gpr_pin[direct_pin_gpr[Pos(g)]]);
            if (o == O(Op::A64GetW)) {
                c.mov(d.cvt32(), dword[r15 + GprOffset(gg)]);
            } else {
                c.mov(d, qword[r15 + GprOffset(gg)]);
            }
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[direct_pin_gpr[Pos(g)]], false);
            }
        } else {
            const Reg64 d = DefGpr(g);
            if (o == O(Op::A64GetW)) {
                c.mov(d.cvt32(), dword[r15 + GprOffset(gg)]);
            } else {
                c.mov(d, qword[r15 + GprOffset(gg)]);
            }
        }
        break;
    }
    case Op::A64SetX: case Op::A64SetW: case Op::A64SetSP: {
        if (skip_set[Pos(g)]) {
            break;
        }
        const int gg = GuestGprOf(i);
        if (sunk_add_at_set[Pos(g)] >= 0) {
            const InstRec& ai = I(static_cast<u32>(sunk_add_at_set[Pos(g)]));
            const bool is_sub = ai.opcode == O(Op::Sub32) || ai.opcode == O(Op::Sub64);
            const bool is_w = (ai.type & kU64) != 0;
            const Reg64 p = R(gpr_pin[gg]);
            const Reg p_ = is_w ? static_cast<const Reg&>(p) : static_cast<const Reg&>(p.cvt32());
            const u32 im = static_cast<u32>(Imm(ai, 1));
            is_sub ? c.sub(p_, im) : c.add(p_, im);
            break;
        }
        const int va = o == O(Op::A64SetSP) ? 0 : 1;
        const bool is_word = o == O(Op::A64SetW);
        if (gpr_pin[gg] >= 0) {
            const Reg64 p = R(gpr_pin[gg]);
            if (IsImm(i, va)) {
                if (is_word) {
                    c.mov(p.cvt32(), static_cast<u32>(Imm(i, va)));
                } else if (page_base_val != 0 && Imm(i, va) == page_base_val) {
                    c.mov(p, GetPageBaseReg());
                } else {
                    c.mov(p, Imm(i, va));
                }
            } else {
                const Reg64 v = ValGpr(Ref(i, va));
                if (is_word) {
                    if (v.getIdx() != p.getIdx() || zext_bits[Ref(i, va) - base] > 32) c.mov(p.cvt32(), v.cvt32());
                } else if (v.getIdx() != p.getIdx()) {
                    c.mov(p, v);
                }
                if (realias_set[Pos(g)] && !L(Ref(i, va)).alias) {
                    const u32 vref = Ref(i, va);
                    FreeValue(vref);
                    Alias(vref, gpr_pin[gg], false);
                }
            }
        } else if (gpr_xmm_pin[gg] >= 0) {
            const Xmm px = X(gpr_xmm_pin[gg]);
            const u8 lane = static_cast<u8>(gpr_xmm_lane[gg]);
            const bool paired = gpr_xmm_partner[gg] >= 0;
            if (is_word) {
                if (IsImm(i, va)) {
                    const Reg64 t = ScratchGpr();
                    c.mov(t.cvt32(), static_cast<u32>(Imm(i, va)));
                    paired ? c.vpinsrq(px, px, t, lane) : c.vmovd(px, t.cvt32());
                } else {
                    const Reg64 v = ValGpr(Ref(i, va));
                    if (paired) {
                        const Reg64 t = ScratchGpr();
                        c.mov(t.cvt32(), v.cvt32());
                        c.vpinsrq(px, px, t, lane);
                    } else {
                        c.vmovd(px, v.cvt32());
                    }
                    if (realias_set[Pos(g)] && !L(Ref(i, va)).alias && gpr_xmm_pin[gg] < 16) {
                        const u32 vref = Ref(i, va);
                        FreeValue(vref);
                        Alias(vref, gpr_xmm_pin[gg], true, lane);
                    }
                }
            } else if (!paired && i.args[va].kind == 1 && L(Ref(i, va)).xmm >= 0 && L(Ref(i, va)).xmm_lane == 0) {
                const Xmm v = ValXmm(Ref(i, va));
                if (v.getIdx() != px.getIdx()) {
                    c.vmovq(px, v);
                }
                if (realias_set[Pos(g)] && !L(Ref(i, va)).alias && gpr_xmm_pin[gg] < 16) {
                    const u32 vref = Ref(i, va);
                    FreeValue(vref);
                    Alias(vref, gpr_xmm_pin[gg], true, lane);
                }
            } else {
                const Reg64 v = ArgGpr(i, va);
                paired ? c.vpinsrq(px, px, v, lane) : c.vmovq(px, v);
                if (realias_set[Pos(g)] && i.args[va].kind == 1 && !L(Ref(i, va)).alias && gpr_xmm_pin[gg] < 16) {
                    const u32 vref = Ref(i, va);
                    FreeValue(vref);
                    Alias(vref, gpr_xmm_pin[gg], true, lane);
                }
            }
        } else {
            const Address m = qword[r15 + GprOffset(gg)];
            if (is_word) {
                if (IsImm(i, va)) {
                    const u32 im = static_cast<u32>(Imm(i, va));
                    if (im <= 0x7FFFFFFFu) {
                        c.mov(m, im);
                    } else {
                        const Reg64 t = ScratchGpr();
                        c.mov(t.cvt32(), im);
                        c.mov(m, t);
                    }
                } else {
                    const u32 vref = Ref(i, va);
                    const Reg64 v = ValGpr(vref);
                    if (vref >= base && vref < base + zext_bits.size() && zext_bits[vref - base] <= 32) {
                        c.mov(m, v);
                    } else {
                        const Reg64 t = ScratchGpr();
                        c.mov(t.cvt32(), v.cvt32());
                        c.mov(m, t);
                    }
                }
            } else if (IsImm(i, va) && page_base_val != 0 && Imm(i, va) == page_base_val) {
                c.mov(m, GetPageBaseReg());
            } else if (FitsImm32(i, va)) {
                c.mov(m, Imm(i, va));  // sign extended
            } else {
                const Reg64 v = ArgGpr(i, va);
                c.mov(m, v);
            }
        }
        break;
    }
    case Op::A64GetQ: case Op::A64GetD: case Op::A64GetS: {
        const int q = static_cast<int>(Imm(i, 0));
        if (q_pin[q] >= 0) {
            const Xmm p = X(q_pin[q]);
            if (alias_ok[Pos(g)]) {
                Alias(g, q_pin[q], true);
                break;
            }
            const Xmm d = DefXmm(g);
            if (o == O(Op::A64GetQ) || get_q_clean[Pos(g)]) {
                c.vmovaps(d, p);
            } else if (o == O(Op::A64GetD)) {
                c.vmovq(d, p);
            } else {
                c.vinsertps(d, p, p, 0x0E);
            }
        } else {
            const Xmm d = DefXmm(g);
            const int off = kStV + 16 * q;
            if (o == O(Op::A64GetQ)) {
                c.vmovups(d, ptr[r15 + off]);
            } else if (o == O(Op::A64GetD)) {
                c.vmovq(d, qword[r15 + off]);
            } else {
                c.vmovd(d, dword[r15 + off]);
            }
        }
        break;
    }
    case Op::A64SetQ: case Op::A64SetD: case Op::A64SetS: {
        if (skip_set[Pos(g)]) {
            break;
        }
        const int q = static_cast<int>(Imm(i, 0));
        if (q_pin[q] >= 0 && i.args[1].kind == 1 && IsZeroVec(Ref(i, 1))) {
            const Xmm p = X(q_pin[q]);
            c.vxorps(p, p, p);
            break;
        }
        int bits = 128;
        if (i.args[1].kind == 1) {
            const u32 r1 = Ref(i, 1) - base;
            bits = xmm_zext_bits[r1];
            if (!xmm_class[r1] && !(I(Ref(i, 1)).type & kU128) && L(Ref(i, 1)).xmm < 0) {
                // ValXmm loads GPR via vmovq -> upper 64 bits are zero (and upper 96 bits if zext_bits <= 32).
                bits = std::min(bits, zext_bits[r1] <= 32 ? 32 : 64);
            }
        } else {
            bits = Imm(i, 1) <= 0xFFFFFFFFull ? 32 : 64;
        }
        const Xmm v = ArgXmm(i, 1);
        const bool full = o == O(Op::A64SetQ) || bits <= (o == O(Op::A64SetD) ? 64 : 32);
        if (q_pin[q] >= 0) {
            const Xmm p = X(q_pin[q]);
            if (full) {
                if (v.getIdx() != p.getIdx()) {
                    c.vmovaps(p, v);
                }
                if (realias_set[Pos(g)] && i.args[1].kind == 1 && !L(Ref(i, 1)).alias) {
                    const u32 vref = Ref(i, 1);
                    FreeValue(vref);
                    Alias(vref, q_pin[q], true);
                }
            } else if (o == O(Op::A64SetD)) {
                c.vmovq(p, v);
            } else {
                c.vinsertps(p, v, v, 0x0E);
            }
        } else {
            const int off = kStV + 16 * q;
            if (full) {
                c.vmovups(ptr[r15 + off], v);
            } else if (o == O(Op::A64SetD)) {
                const Xmm t = ScratchXmm();
                c.vmovq(t, v);
                c.vmovups(ptr[r15 + off], t);
            } else {
                const Xmm t = ScratchXmm();
                c.vinsertps(t, v, v, 0x0E);
                c.vmovups(ptr[r15 + off], t);
            }
        }
        break;
    }
    case Op::A64SetNZCV: {
        flags_written = true;
        if (live_after[Pos(g)]) {
            const Reg64 v = ArgGpr(i, 0);
            c.mov(dword[r15 + kStNZCV], v.cvt32());
        }
        break;
    }
    case Op::A64SetNZCVRaw: {
        flags_written = true;
        if (live_after[Pos(g)]) {
            const Reg64 v = ArgGpr(i, 0);
            c.mov(dword[r15 + kStNZCV], v.cvt32());
        }
        break;
    }
    case Op::A64GetNZCVRaw: {
        NeedArmFlags();
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), dword[r15 + kStNZCV]);
        break;
    }
    case Op::A64GetCFlag: {
        NeedArmFlags();
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), dword[r15 + kStNZCV]);
        c.shr(d.cvt32(), 29);
        c.and_(d.cvt32(), 1);
        break;
    }
    case Op::A64GetFPCR: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), dword[r15 + offsetof(AotGuestState, fpcr)]);
        break;
    }
    case Op::A64GetCTR: {
        // Same virtual cache geometry as ArmDynarmic64 and the reference JIT.
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), 0x8444c004u);
        break;
    }
    case Op::A64GetTPIDRRO: {
        const Reg64 d = DefGpr(g);
        c.mov(d, qword[r15 + kStTpidrro]);
        break;
    }
    case Op::A64GetTPIDR: {
        const Reg64 d = DefGpr(g);
        c.mov(d, qword[r15 + kStTpidr]);
        break;
    }
    case Op::A64SetTPIDR: {
        const Reg64 v = ArgGpr(i, 0);
        c.mov(qword[r15 + kStTpidr], v);
        break;
    }
    case Op::A64DataMemoryBarrier: case Op::A64DataSynchronizationBarrier:
        c.mfence();
        break;
    case Op::A64InstructionSynchronizationBarrier:
        break;
    case Op::A64ClearExclusive:
        if (i.nargs == 3) {  // PairExclusives: write the reservation
            c.mov(qword[r15 + kStExclAddr], ArgGpr(i, 0));
            c.mov(qword[r15 + kStExclValue], ArgGpr(i, 1));
            c.mov(dword[r15 + kStExclSize], ReservationSize(static_cast<int>(Imm(i, 2))));
            break;
        }
        c.mov(qword[r15 + kStExclAddr], ~u64{0});
        break;
    case Op::A64GetCNTPCT: {
        // Call the emulator's 19.2 MHz wall-clock callback (fast_svc(st, 0x1E)) when present so
        // CNTPCT_EL0 matches Dynarmic::GetCNTPCT() and svcGetSystemTick; fall back to rdtsc otherwise.
        EvictGpr(0);
        gpr_owner[0] = kScratchOwner;
        locked_gpr |= 1u << 0;
        const SaveSet s = LiveVolatile();
        if (max_slots == 0) max_slots = 1;  // ensure framed alignment matching kColdSubFramed
        const int cold_sub = ColdSub();
        Label use_rdtsc, done_cnt;
        c.cmp(qword[r15 + kStFastSvc], 0);
        c.je(use_rdtsc, CodeGenerator::T_AUTO);
        c.sub(rsp, cold_sub);
        Save(s);
        c.mov(rcx, r15);
        c.mov(edx, 0x1Eu);
        c.call(qword[r15 + kStFastSvc]);
        Restore(s);
        c.add(rsp, cold_sub);
        c.jmp(done_cnt, CodeGenerator::T_AUTO);
        c.L(use_rdtsc);
        c.push(rdx);
        c.rdtsc();
        c.shl(rdx, 32);
        c.or_(rax, rdx);
        c.pop(rdx);
        c.L(done_cnt);
        const Reg64 d = DefGpr(g);
        if (d.getIdx() != 0) c.mov(d, rax);
        break;
    }
    case Op::A64ExclusiveReadMemory8: case Op::A64ExclusiveReadMemory16:
    case Op::A64ExclusiveReadMemory32: case Op::A64ExclusiveReadMemory64: {
        const Reg64 va = ArgGpr(i, 1);
        // Keep va alive across the load so DefGpr(g) cannot alias va (e.g. LDXR X0, [X0]).
        locked_gpr |= 1u << va.getIdx();
        const Reg64 d = DefGpr(g);
        const int bytes = o == O(Op::A64ExclusiveReadMemory8) ? 1
                        : o == O(Op::A64ExclusiveReadMemory16) ? 2
                        : o == O(Op::A64ExclusiveReadMemory32) ? 4 : 8;
        if (fn.publish_exclusives) {
            locked_gpr |= 1u << d.getIdx();
            PublishReservation(va, d, ScratchGpr());
        }
        const u32 trap_off = static_cast<u32>(c.getSize());
        switch (static_cast<Op>(o)) {
        case Op::A64ExclusiveReadMemory8: c.movzx(d.cvt32(), Mem(va, 8, 0)); break;
        case Op::A64ExclusiveReadMemory16: c.movzx(d.cvt32(), Mem(va, 16, 0)); break;
        case Op::A64ExclusiveReadMemory32: c.mov(d.cvt32(), Mem(va, 32, 0)); break;
        default: c.mov(d, Mem(va, 64, 0)); break;
        }
        EmitFastmemLoadFallback(trap_off, va, 0, bytes, false, d.getIdx());
        if (!(i.flags & InstMonitorHidden)) {
            c.mov(qword[r15 + kStExclAddr], va);
            c.mov(qword[r15 + kStExclValue], d);
            c.mov(dword[r15 + kStExclSize], ReservationSize(bytes));
        }
        break;
    }
    case Op::A64ExclusiveWriteMemory8: case Op::A64ExclusiveWriteMemory16:
    case Op::A64ExclusiveWriteMemory32: case Op::A64ExclusiveWriteMemory64: {
        EvictGpr(0);
        gpr_owner[0] = kScratchOwner;
        locked_gpr |= 1u << 0;
        const Reg64 va = ArgGpr(i, 1);
        locked_gpr |= 1u << va.getIdx();
        const Reg64 val = ArgGpr(i, 2);
        const int bytes = o == O(Op::A64ExclusiveWriteMemory8) ? 1
                        : o == O(Op::A64ExclusiveWriteMemory16) ? 2
                        : o == O(Op::A64ExclusiveWriteMemory32) ? 4 : 8;
        Label fail_excl, fail_excl_cmpxchg, done_excl;
        // expected is in rax
        const auto store = [this, o, va, val, bytes] {
            const u32 trap_off = static_cast<u32>(c.getSize());  // the lock prefix starts the instruction
            c.lock();
            switch (static_cast<Op>(o)) {
            case Op::A64ExclusiveWriteMemory8: c.cmpxchg(Mem(va, 8, 0), val.cvt8()); break;
            case Op::A64ExclusiveWriteMemory16: c.cmpxchg(Mem(va, 16, 0), val.cvt16()); break;
            case Op::A64ExclusiveWriteMemory32: c.cmpxchg(Mem(va, 32, 0), val.cvt32()); break;
            default: c.cmpxchg(Mem(va, 64, 0), val); break;
            }
            EmitFastmemExclusiveFallback(trap_off, va, bytes, val.getIdx());
        };
        // A published reservation is over if another core stored there, even the same value: the head of a
        // lock-free list may come back while its next entry has changed. The slot stays set until the store is
        // done, so that a store by another core waits for the lock before its thread goes on.
        const auto published_store = [this, store, va](const Label& stored, const auto& expected) {
            Label over, unlock_failed;
            LockMonitor();
            c.mov(rax, qword[r15 + kStExclOwn]);
            c.cmp(qword[rax], va);
            c.jne(unlock_failed, CodeGenerator::T_NEAR);
            expected(over);
            store();
            c.jne(over, CodeGenerator::T_NEAR);
            EndReservations(va);
            UnlockMonitor();
            c.xor_(eax, eax);
            c.jmp(stored, CodeGenerator::T_NEAR);
            c.L(over);
            c.mov(rax, qword[r15 + kStExclOwn]);
            c.mov(qword[rax], -1);
            c.L(unlock_failed);
            UnlockMonitor();
            c.mov(eax, 1);
        };
        Label published;
        const bool paired = i.args[0].kind == 1;  // PairExclusives: the address is that of the load, whose value is argument 0
        const auto paired_value = [this, &i] {
            const Loc& sl = L(i.args[0].ref);
            if (sl.gpr >= 0) {
                c.mov(rax, R(sl.gpr));
            } else if (sl.xmm >= 0) {
                sl.xmm_lane ? c.vpextrq(rax, X(sl.xmm), 1) : c.vmovq(rax, X(sl.xmm));
            } else {
                c.mov(rax, qword[rsp + 16 * sl.slot]);
            }
        };
        if (paired) {
            c.mov(qword[r15 + kStExclAddr], ~u64{0});
        } else {
            c.mov(rax, qword[r15 + kStExclAddr]);
            c.mov(qword[r15 + kStExclAddr], ~u64{0});
            c.cmp(rax, va);
            c.jne(fail_excl, CodeGenerator::T_NEAR);
        }
        if (paired && fn.publish_exclusives) {
            published_store(done_excl, [&](Label&) { paired_value(); });
        } else {
            if (paired) {
                paired_value();
            } else {
                // A store may be narrower than its LDXR (Crash Bandicoot: LDXR X, then STXR W), as
                // Dynarmic allows: cmpxchg compares the low bytes of the value. A wider one fails.
                c.test(dword[r15 + kStExclSize], kExclusivePublished);
                c.jnz(published, CodeGenerator::T_NEAR);
                c.cmp(dword[r15 + kStExclSize], static_cast<u32>(bytes));
                c.jb(fail_excl, CodeGenerator::T_NEAR);
                c.mov(rax, qword[r15 + kStExclValue]);
            }
            store();
            c.jne(fail_excl_cmpxchg, CodeGenerator::T_NEAR);
            Label reserved, ended;
            c.mov(rax, qword[r15 + kStExclSlots]);
            for (u32 core = 0; core < kExclusiveSlots; ++core) {
                c.cmp(qword[rax + 8 * core], va);
                c.je(reserved, CodeGenerator::T_NEAR);
            }
            c.L(ended);
            deferred.push_back([this, va, reserved, ended]() mutable {
                c.L(reserved);
                LockMonitor();
                EndReservations(va);
                UnlockMonitor();
                c.jmp(ended, CodeGenerator::T_NEAR);
            });
            c.xor_(eax, eax);
        }
        c.L(done_excl);
        if (!paired) {
            deferred.push_back([this, published_store, published, bytes, done_excl]() mutable {
                c.L(published);
                published_store(done_excl, [&](Label& over) {
                    c.cmp(byte[r15 + kStExclSize], bytes);
                    c.jb(over, CodeGenerator::T_NEAR);
                    c.mov(rax, qword[r15 + kStExclValue]);
                });
                c.jmp(done_excl, CodeGenerator::T_NEAR);
            });
        }
        deferred.push_back([this, fail_excl_cmpxchg, fail_excl, done_excl]() mutable {
            c.L(fail_excl_cmpxchg);
            c.pause();
            c.L(fail_excl);
            c.mov(eax, 1);
            c.jmp(done_excl, CodeGenerator::T_NEAR);
        });
        // Release val scratch before allocating d & running StoreTracked (keeps peak locked GPRs <= 3)
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != 0 && r != va.getIdx()) {
                gpr_owner[r] = kFree;
            }
        }
        locked_gpr = (1u << 0) | ((gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u);
        const Reg64 d = DefGpr(g);
        if (d.getIdx() != 0) c.mov(d.cvt32(), eax);
        gpr_owner[0] = (d.getIdx() == 0) ? static_cast<int>(g) : kFree;
        locked_gpr = ((gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u) | (1u << d.getIdx());
        StoreTracked(i, va, bytes, 0, d.getIdx());
        break;
    }
    case Op::A64CallSupervisor: case Op::A64ExceptionRaised: {
        const u64 pc = o == O(Op::A64CallSupervisor) ? GuestPc(blk->end_pc) : Imm(i, 0);
        const u32 svc_num = o == O(Op::A64CallSupervisor) ? static_cast<u32>(Imm(i, 0)) : 0u;
        if (o == O(Op::A64CallSupervisor) && !host_entry &&
            blk->kind == static_cast<u32>(BlockKind::Jump) &&
            (svc_num == 0x10u || svc_num == 0x1Eu)) {
            Label slow_svc;
            c.cmp(qword[r15 + kStFastSvc], 0);
            c.je(slow_svc, CodeGenerator::T_NEAR);
            CompareHalt(c);
            c.jb(slow_svc, CodeGenerator::T_NEAR);
            if (svc_num == 0x10u) {
                // GetCurrentProcessorNumber: pure read of core_index -> X0.
                if (gpr_pin[0] >= 0) {
                    c.mov(R(gpr_pin[0]).cvt32(), dword[r15 + kStCoreIndex]);
                } else {
                    const Reg64 t = ScratchGpr();
                    c.mov(t.cvt32(), dword[r15 + kStCoreIndex]);
                    c.mov(qword[r15 + kStX], t);
                }
            } else {
                // GetSystemTick: direct C++ callback without unwinding the AOT trampoline.
                SaveSet s = LiveVolatile();
                for (int k = 0; k < 7; ++k) {
                    if (kVolatileGpr[k] == gpr_pin[0]) s.gpr &= ~(1u << k);  // the result goes there
                }
                if (max_slots == 0) max_slots = 1;  // ensure framed alignment matching kColdSubFramed
                const int cold_sub = ColdSub();
                c.sub(rsp, cold_sub);
                Save(s);
                c.mov(rcx, r15);
                c.mov(edx, svc_num);
                c.call(qword[r15 + kStFastSvc]);
                if (gpr_pin[0] >= 0) {
                    c.mov(R(gpr_pin[0]), rax);
                } else {
                    c.mov(qword[r15 + kStX], rax);
                }
                Restore(s);
                c.add(rsp, cold_sub);
            }
            const size_t bi_snap = cur_bi;
            deferred.push_back([this, slow_svc, svc_num, pc, bi_snap]() mutable {
                c.L(slow_svc);
                c.mov(dword[r15 + 876], svc_num);
                c.mov(rax, pc);
                c.mov(qword[r15 + kStPC], rax);
                SetExit(AotExitSvc);
                c.xor_(eax, eax);
                const int r_snap = BlockRegion(bi_snap);
                if (r_snap > 0 || per_exit_flush) {
                    if (RegionHasLocalPins(r_snap)) {
                        FlushRegionToGlobalAbi(r_snap,
                                               (r_snap > 0 || CallLiveness()) ? may_def_out[bi_snap] : must_def_out[bi_snap],
                                               (r_snap > 0 || CallLiveness()) ? q_may_def_out[bi_snap] : q_must_def_out[bi_snap]);
                    }
                    c.jmp(epi_raw, CodeGenerator::T_NEAR);
                } else {
                    c.jmp(epi, CodeGenerator::T_NEAR);
                }
            });
            break;
        }
        if (o == O(Op::A64CallSupervisor)) c.mov(dword[r15 + 876], svc_num);
        c.mov(rax, pc);
        c.mov(qword[r15 + kStPC], rax);
        SetExit(o == O(Op::A64CallSupervisor) ? AotExitSvc : AotExitUnsupported);
        c.xor_(eax, eax);
        const int r_cur = BlockRegion(cur_bi);
        if (r_cur > 0 || per_exit_flush) {
            if (RegionHasLocalPins(r_cur)) {
                FlushRegionToGlobalAbi(r_cur,
                                       (r_cur > 0 || CallLiveness()) ? may_def_out[cur_bi] : must_def_out[cur_bi],
                                       (r_cur > 0 || CallLiveness()) ? q_may_def_out[cur_bi] : q_must_def_out[cur_bi]);
            }
            c.jmp(epi_raw, CodeGenerator::T_NEAR);
        } else {
            c.jmp(epi, CodeGenerator::T_NEAR);
        }
        return false;
    }
    // ---- flags
    case Op::NZCVFromPackedFlags: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), static_cast<u32>(Imm(i, 0)));
        break;
    }
    case Op::GetCFlagFromNZCV: {
        const Reg64 d = DefGpr(g, 0);
        c.shr(d.cvt32(), 29);
        c.and_(d.cvt32(), 1);
        break;
    }
    case Op::ConditionalSelect32: case Op::ConditionalSelect64: case Op::ConditionalSelectNZCV: {
        if (o == O(Op::ConditionalSelectNZCV) && !needed[Pos(g)]) {
            break;
        }
        const u32 cond = static_cast<u32>(Imm(i, 0));
        if (fused[Pos(g)] && cond < 14 && xmm_class[Pos(g)] && o != O(Op::ConditionalSelectNZCV)) {
            const InstRec& compare = I(static_cast<u32>(fuse_src[Pos(g)]));
            if (SrcOf(compare) == Src::FpCmp) {
                const bool wide = o == O(Op::ConditionalSelect64);
                const auto zero = [&](int a) { return IsImm(i, a) && (Imm(i, a) & (wide ? ~u64{0} : 0xFFFFFFFFu)) == 0; };
                // A constant is best read where the mask is ones
                const u32 flip = IsImm(i, 2) && !IsImm(i, 1) && !zero(2) ? 1 : 0;
                bool inverse;
                const Xmm mask = SelectMask(g, static_cast<u32>(fuse_src[Pos(g)]), cond ^ flip, wide, inverse);
                inverse ^= flip != 0;
                const int yes = inverse ? 2 : 1, no = 3 - yes;  // the operand where the mask is ones, and the other
                if (zero(yes) || zero(no)) {
                    const Xmm v = ArgXmm(i, zero(yes) ? no : yes);
                    const Xmm d = DefXmm(g);
                    zero(yes) ? c.vandnps(d, mask, v) : c.vandps(d, mask, v);
                    break;
                }
                const Xmm x = IsImm(i, yes) ? Xmm() : ArgXmm(i, yes);
                const Xmm y = ArgXmm(i, no);
                const Xmm d = DefXmm(g);
                if (IsImm(i, yes)) {
                    const Address value = ptr[rip + scalar_constants[Imm(i, yes) & (wide ? ~u64{0} : 0xFFFFFFFFu)]];
                    wide ? c.vblendvpd(d, y, value, mask) : c.vblendvps(d, y, value, mask);
                } else {
                    wide ? c.vblendvpd(d, y, x, mask) : c.vblendvps(d, y, x, mask);
                }
                break;
            }
        }
        const bool by_mask = o != O(Op::ConditionalSelectNZCV) && xmm_class[Pos(g)];
        const auto blend = [&](const Xmm& mask, bool inverse) {
            const Xmm x = ArgXmm(i, inverse ? 2 : 1);
            const Xmm y = ArgXmm(i, inverse ? 1 : 2);
            const Xmm d = DefXmm(g);
            w ? c.vblendvpd(d, y, x, mask) : c.vblendvps(d, y, x, mask);
        };
        if (by_mask && cond < 14) {
            bool inverse;
            if (const std::optional<Xmm> kept = KeptMask(g, cond, w, inverse)) {
                blend(*kept, inverse);
                break;
            }
        }
        // Compute host flags first before loading x and y (keeps peak locked GPRs <= 3).
        // mov / spill / reload in ArgGpr & AllocGpr do not modify x86 flags.
        const CC cc = CondFor(g, cond, fused[Pos(g)] != 0);
        FreeScratch();
        locked_gpr = 0;
        locked_xmm = 0;
        if (by_mask) {
            if (cc == kAlways) {
                DefXmm(g, 1);
                break;
            }
            if (cc == kNever) {
                DefXmm(g, 2);
                break;
            }
            const Reg64 tm = ScratchGpr();
            const bool negate = cc == kAE;
            if (cc == kB || negate) {
                c.sbb(tm, tm);
            } else {
                Setcc(cc, tm.cvt8());  // to the sign, all that a blend reads
                w ? c.shl(tm, 63) : c.shl(tm.cvt32(), 31);
            }
            const Xmm mask = ScratchXmm();
            w ? c.vmovq(mask, tm) : c.vmovd(mask, tm.cvt32());
            gpr_owner[tm.getIdx()] = kFree;
            locked_gpr &= ~(1u << tm.getIdx());
            KeepMask(g, negate ? cond ^ 1 : cond, w, mask);
            blend(mask, negate);
            break;
        }
        // Only MOV and SETcc from here to the CMOVcc: they keep the flags
        const u64 mask = w ? ~u64{0} : 0xFFFFFFFFull;
        const bool imm_x = IsImm(i, 1), imm_y = IsImm(i, 2);
        if (imm_x && imm_y && (Imm(i, 1) & mask) <= 1 && (Imm(i, 2) & mask) == ((Imm(i, 1) & mask) ^ 1)) {  // CSET
            const Reg64 d = DefGpr(g);
            c.mov(d.cvt32(), 0);
            Setcc((Imm(i, 1) & mask) == 1 ? cc : CC(cc ^ 1), d.cvt8());
            break;
        }
        // Start from the operand that is there already, the constant, or the operand whose register can be taken over
        const auto in_place = [&](int a) { return def_pin[Pos(g)] >= 0 && !IsImm(i, a) && L(Ref(i, a)).gpr == def_pin[Pos(g)]; };
        const bool from_x = in_place(1) || (!in_place(2) && (imm_x ? !imm_y : !imm_y && !DiesInGpr(g, 2) && DiesInGpr(g, 1)));
        const int from = from_x ? 1 : 2;
        const Reg64 other = ArgGpr(i, 3 - from);
        const Reg64 d = DefGpr(g, IsImm(i, from) ? -1 : from);
        if (IsImm(i, from)) c.mov(d, Imm(i, from) & mask);
        const CC move = from_x ? CC(cc ^ 1) : cc;
        w ? Cmov(move, d, other) : Cmov32(move, d, other);
        break;
    }
    // ---- integer
    case Op::Add32: case Op::Add64: case Op::Sub32: case Op::Sub64: {
        const bool sub = o == O(Op::Sub32) || o == O(Op::Sub64);
        const bool flags = !pseudo_of[Pos(g)].empty() || (sink_jump_nzcv && static_cast<s32>(g) == sink_jump_op);
        if (addr_folded_only[Pos(g)] || (last[Pos(g)] == Pos(g) && !flags)) {
            break;  // folded into memory operands or only read by a re-emitted compare
        }
        const bool carry_imm = IsImm(i, 2);
        const u64 cin = carry_imm ? Imm(i, 2) : 0;
        const bool neutral_carry = carry_imm && ((sub && cin == 1) || (!sub && cin == 0));
        // Direct 64-bit RMW on an unpinned guest GPR (`add/sub qword[r15+off], imm32`)
        if (rmw_mem_gpr[Pos(g)] >= 0) {
            const Address m = qword[r15 + GprOffset(rmw_mem_gpr[Pos(g)])];
            const u32 im = static_cast<u32>(Imm(i, 1));
            sub ? c.sub(m, im) : c.add(m, im);
            break;
        }
        // Direct in-place update on a pinned guest GPR (eliminates `lea tmp, [pin+imm]; mov pin, tmp`)
        if (inplace_pin[Pos(g)] >= 0) {
            const Reg64 p = R(gpr_pin[inplace_pin[Pos(g)]]);
            const Reg p_ = w ? static_cast<const Reg&>(p) : static_cast<const Reg&>(p.cvt32());
            if (FitsImm32(i, 1, w)) {
                const u32 im = static_cast<u32>(Imm(i, 1));
                sub ? c.sub(p_, im) : c.add(p_, im);
            } else if (alu_mem_rhs[Pos(g)] >= 0) {
                const int gg = alu_mem_rhs[Pos(g)];
                const Address m = w ? qword[r15 + GprOffset(gg)] : dword[r15 + GprOffset(gg)];
                sub ? c.sub(p_, m) : c.add(p_, m);
            } else {
                const Reg64 b = ArgGpr(i, 1);
                const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                sub ? c.sub(p_, b_) : c.add(p_, b_);
            }
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[inplace_pin[Pos(g)]], false);
            }
            break;
        }
        // Direct LEA into a pinned guest GPR destination (e.g. `lea r10, [rbp + rsi]`)
        if (lea_pin[Pos(g)] >= 0) {
            const Reg64 p = R(gpr_pin[lea_pin[Pos(g)]]);
            const LeaScaleFold& lf = lea_scale_fold[Pos(g)];
            if (lf.scale != 0) {
                const Reg64 breg = ValGpr(lf.base_ref);
                const Reg64 ireg = ValGpr(lf.idx_ref);
                const RegExp addr = lf.disp != 0 ? (breg + ireg * lf.scale + lf.disp) : (breg + ireg * lf.scale);
                w ? c.lea(p, ptr[addr]) : c.lea(p.cvt32(), ptr[addr]);
            } else {
                const Reg64 a = ValGpr(Ref(i, 0));
                if (FitsImm32(i, 1, w)) {
                    const s32 disp = sub ? -static_cast<s32>(static_cast<u32>(Imm(i, 1)))
                                         : static_cast<s32>(static_cast<u32>(Imm(i, 1)));
                    if (w) {
                        c.lea(p, ptr[a + disp]);
                    } else {
                        c.lea(p.cvt32(), ptr[a + disp]);
                    }
                } else {
                    const Reg64 b = ValGpr(Ref(i, 1));
                    if (w) {
                        c.lea(p, ptr[a + b]);
                    } else {
                        c.lea(p.cvt32(), ptr[a + b]);
                    }
                }
            }
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[lea_pin[Pos(g)]], false);
            }
            break;
        }
        // Scaled-index LEA into a general GPR (`lea d, [base + idx*scale + disp]`)
        if (lea_scale_fold[Pos(g)].scale != 0) {
            const LeaScaleFold& lf = lea_scale_fold[Pos(g)];
            const Reg64 breg = ValGpr(lf.base_ref);
            const Reg64 ireg = ValGpr(lf.idx_ref);
            const Reg64 d = DefGpr(g);
            const RegExp addr = lf.disp != 0 ? (breg + ireg * lf.scale + lf.disp) : (breg + ireg * lf.scale);
            w ? c.lea(d, ptr[addr]) : c.lea(d.cvt32(), ptr[addr]);
            break;
        }
        // CMP (Sub with dead result, neutral carry, only flags needed): emit `cmp` directly without copying arg 0
        if (sub && neutral_carry && last[Pos(g)] == Pos(g) && flags) {
            if (cmp_mem_arg0[Pos(g)] >= 0) {
                const int gg = cmp_mem_arg0[Pos(g)];
                const u32 im = static_cast<u32>(Imm(i, 1));
                w ? c.cmp(qword[r15 + GprOffset(gg)], im) : c.cmp(dword[r15 + GprOffset(gg)], im);
            } else {
                const Reg64 a = ArgGpr(i, 0);
                const Reg a_ = w ? static_cast<const Reg&>(a) : static_cast<const Reg&>(a.cvt32());
                if (FitsImm32(i, 1, w)) {
                    c.cmp(a_, static_cast<u32>(Imm(i, 1)));
                } else if (cmp_mem_arg1[Pos(g)] >= 0) {
                    const int gg = cmp_mem_arg1[Pos(g)];
                    w ? c.cmp(a, qword[r15 + GprOffset(gg)]) : c.cmp(a.cvt32(), dword[r15 + GprOffset(gg)]);
                } else {
                    const Reg64 b = ArgGpr(i, 1);
                    const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                    c.cmp(a_, b_);
                }
            }
            FreeScratch();
            locked_gpr = 0;
            CapturePseudo(g, true, false);
            break;
        }
        // 3-operand LEA avoids a `mov d, a` copy when operand 0 is an alias or stays live
        if (!flags && neutral_carry && i.args[0].kind == 1 && alu_mem_rhs[Pos(g)] < 0) {
            const u32 a0 = Ref(i, 0);
            const Loc& l0 = L(a0);
            const bool can_reuse0 = def_pin[Pos(g)] < 0 && l0.gpr >= 0 && !l0.alias && last[a0 - base] == Pos(g) && gpr_owner[l0.gpr] == static_cast<int>(a0);
            if (!can_reuse0) {
                if (FitsImm32(i, 1, w)) {
                    const s64 raw = static_cast<s64>(Imm(i, 1));
                    const s64 disp = sub ? -raw : raw;
                    if (!w || (disp >= INT32_MIN && disp <= INT32_MAX && !(sub && raw == INT64_MIN))) {
                        const Reg64 a = ValGpr(a0);
                        const Reg64 d = DefGpr(g);
                        const s32 d32 = sub ? -static_cast<s32>(static_cast<u32>(Imm(i, 1)))
                                            : static_cast<s32>(static_cast<u32>(Imm(i, 1)));
                        if (w) {
                            c.lea(d, ptr[a + d32]);
                        } else {
                            c.lea(d.cvt32(), ptr[a + d32]);
                        }
                        break;
                    }
                } else if (!sub && i.args[1].kind == 1) {
                    const Reg64 a = ValGpr(a0);
                    const Reg64 b = ValGpr(Ref(i, 1));
                    const Reg64 d = DefGpr(g);
                    if (w) {
                        c.lea(d, ptr[a + b]);
                    } else {
                        c.lea(d.cvt32(), ptr[a + b]);
                    }
                    break;
                }
            }
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        const auto emit_op = [&](bool with_carry) {
            if (FitsImm32(i, 1, w)) {
                const u32 im = static_cast<u32>(Imm(i, 1));
                if (sub) {
                    with_carry ? c.sbb(d_, im) : c.sub(d_, im);
                } else {
                    with_carry ? c.adc(d_, im) : c.add(d_, im);
                }
            } else if (alu_mem_rhs[Pos(g)] >= 0) {
                const int gg = alu_mem_rhs[Pos(g)];
                const Address m = w ? qword[r15 + GprOffset(gg)] : dword[r15 + GprOffset(gg)];
                if (sub) {
                    with_carry ? c.sbb(d_, m) : c.sub(d_, m);
                } else {
                    with_carry ? c.adc(d_, m) : c.add(d_, m);
                }
            } else {
                const Reg64 b = ArgGpr(i, 1);
                const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                if (sub) {
                    with_carry ? c.sbb(d_, b_) : c.sub(d_, b_);
                } else {
                    with_carry ? c.adc(d_, b_) : c.add(d_, b_);
                }
            }
        };
        if (!carry_imm) {
            const Reg64 cr = ArgGpr(i, 2);
            c.bt(cr.cvt32(), 0);
            if (sub) {
                c.cmc();
            }
            emit_op(true);
        } else if (neutral_carry) {
            emit_op(false);
        } else {
            c.stc();
            emit_op(true);
        }
        FreeScratch();
        locked_gpr = 0;
        CapturePseudo(g, sub);
        break;
    }
    case Op::And32: case Op::And64: case Op::Or32: case Op::Or64: case Op::Eor32: case Op::Eor64: {
        const bool flags = !pseudo_of[Pos(g)].empty() || (sink_jump_nzcv && static_cast<s32>(g) == sink_jump_op);
        if (last[Pos(g)] == Pos(g) && !flags) {
            break;
        }
        // TST (And with dead result, only flags needed): emit `test` directly without copying arg 0
        if ((o == O(Op::And32) || o == O(Op::And64)) && last[Pos(g)] == Pos(g) && flags) {
            const Reg64 a = ArgGpr(i, 0);
            const Reg a_ = w ? static_cast<const Reg&>(a) : static_cast<const Reg&>(a.cvt32());
            if (FitsImm32(i, 1, w)) {
                TestImm(a, static_cast<u32>(Imm(i, 1)), w);
            } else {
                const Reg64 b = ArgGpr(i, 1);
                const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
                c.test(a_, b_);
            }
            FreeScratch();
            locked_gpr = 0;
            CapturePseudo(g, false, true);
            break;
        }
        // Direct 64-bit RMW on an unpinned guest GPR (`and/or/xor qword[r15+off], imm32`)
        if (rmw_mem_gpr[Pos(g)] >= 0) {
            const Address m = qword[r15 + GprOffset(rmw_mem_gpr[Pos(g)])];
            const u32 im = static_cast<u32>(Imm(i, 1));
            if (o == O(Op::And64)) {
                c.and_(m, im);
            } else if (o == O(Op::Or64)) {
                c.or_(m, im);
            } else {
                c.xor_(m, im);
            }
            break;
        }
        // Non-destructive fast paths for common AND masks when flags are dead
        if ((o == O(Op::And32) || o == O(Op::And64)) && !flags && IsImm(i, 1)) {
            const u64 im = w ? Imm(i, 1) : (Imm(i, 1) & 0xFFFFFFFFull);
            if (im == 0xFFull) {
                const Reg64 a = ArgGpr(i, 0);
                const Reg64 d = DefGpr(g);
                c.movzx(d.cvt32(), a.cvt8());
                break;
            }
            if (im == 0xFFFFull) {
                const Reg64 a = ArgGpr(i, 0);
                const Reg64 d = DefGpr(g);
                c.movzx(d.cvt32(), a.cvt16());
                break;
            }
            if (w && im == 0xFFFFFFFFull) {
                const Reg64 a = ArgGpr(i, 0);
                const Reg64 d = DefGpr(g);
                c.mov(d.cvt32(), a.cvt32());
                break;
            }
            if (w && im <= 0xFFFFFFFFull && im > 0x7FFFFFFFull) {
                // 32-bit AND implicitly zeroes upper 32 bits, avoiding a 10-byte movabs + scratch reg
                const Reg64 d = DefGpr(g, 0);
                c.and_(d.cvt32(), static_cast<u32>(im));
                break;
            }
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        if (FitsImm32(i, 1, w)) {
            const u32 im = static_cast<u32>(Imm(i, 1));
            if (o == O(Op::And32) || o == O(Op::And64)) {
                c.and_(d_, im);
            } else if (o == O(Op::Or32) || o == O(Op::Or64)) {
                c.or_(d_, im);
            } else {
                c.xor_(d_, im);
            }
        } else if (alu_mem_rhs[Pos(g)] >= 0) {
            const int gg = alu_mem_rhs[Pos(g)];
            const Address m = w ? qword[r15 + GprOffset(gg)] : dword[r15 + GprOffset(gg)];
            if (o == O(Op::And32) || o == O(Op::And64)) {
                c.and_(d_, m);
            } else if (o == O(Op::Or32) || o == O(Op::Or64)) {
                c.or_(d_, m);
            } else {
                c.xor_(d_, m);
            }
        } else {
            const Reg64 b = ArgGpr(i, 1);
            const Reg b_ = w ? static_cast<const Reg&>(b) : static_cast<const Reg&>(b.cvt32());
            if (o == O(Op::And32) || o == O(Op::And64)) {
                c.and_(d_, b_);
            } else if (o == O(Op::Or32) || o == O(Op::Or64)) {
                c.or_(d_, b_);
            } else {
                c.xor_(d_, b_);
            }
        }
        FreeScratch();
        locked_gpr = 0;
        CapturePseudo(g, false, true);
        break;
    }
    case Op::AndNot32: case Op::AndNot64: {
        const Reg64 a = ArgGpr(i, 0);
        const Reg64 b = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g);
        if (w) {
            c.andn(d, b, a);
        } else {
            c.andn(d.cvt32(), b.cvt32(), a.cvt32());
        }
        FreeScratch();
        locked_gpr = 0;
        CapturePseudo(g, false, true);
        break;
    }
    case Op::Not32: case Op::Not64: {
        const Reg64 d = DefGpr(g, 0);
        w ? c.not_(d) : c.not_(d.cvt32());
        break;
    }
    case Op::Mul32: case Op::Mul64: {
        if (FitsImm32(i, 1, w)) {
            const Reg64 a = ArgGpr(i, 0);
            const Reg64 d = DefGpr(g);
            const int imm = static_cast<int>(Imm(i, 1));
            w ? c.imul(d, a, imm) : c.imul(d.cvt32(), a.cvt32(), imm);
            break;
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg64 b = ArgGpr(i, 1);
        w ? c.imul(d, b) : c.imul(d.cvt32(), b.cvt32());
        break;
    }
    case Op::UnsignedMultiplyHigh64: {
        locked_gpr |= 1u << 2;
        EvictGpr(2);
        gpr_owner[2] = kScratchOwner;
        locked_gpr |= 1u << 2;
        c.mov(rdx, ArgGpr(i, 0));
        const Reg64 b = ArgGpr(i, 1);
        FreeScratch();
        locked_gpr = 1u << b.getIdx();
        const Reg64 d = DefGpr(g);
        c.mulx(d, d, b);  // the high half is written last
        break;
    }
    case Op::SignedMultiplyHigh64: {
        locked_gpr |= (1u << 0) | (1u << 2);  // evicting one must not move its value into the other
        EvictGpr(0);
        EvictGpr(2);
        gpr_owner[0] = kScratchOwner;
        gpr_owner[2] = kScratchOwner;
        locked_gpr |= (1u << 0) | (1u << 2);
        {
            const Reg64 a = ArgGpr(i, 0);
            c.mov(rax, a);
        }
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != 0 && r != 2) gpr_owner[r] = kFree;
        }
        locked_gpr = (1u << 0) | (1u << 2);
        const Reg64 b = ArgGpr(i, 1);
        c.imul(b);
        gpr_owner[0] = kFree;
        gpr_owner[2] = static_cast<int>(g);
        L(g).gpr = 2;
        L(g).defined = true;
        break;
    }
    case Op::UnsignedDiv32: case Op::UnsignedDiv64: case Op::SignedDiv32: case Op::SignedDiv64: {
        const bool is_signed = o == O(Op::SignedDiv32) || o == O(Op::SignedDiv64);
        locked_gpr |= (1u << 0) | (1u << 2);  // evicting one must not move its value into the other
        EvictGpr(0);
        EvictGpr(2);
        gpr_owner[0] = kScratchOwner;
        gpr_owner[2] = kScratchOwner;
        locked_gpr |= (1u << 0) | (1u << 2);
        {
            const Reg64 a = ArgGpr(i, 0);
            w ? c.mov(rax, a) : c.mov(eax, a.cvt32());
        }
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != 0 && r != 2) gpr_owner[r] = kFree;
        }
        locked_gpr = (1u << 0) | (1u << 2);
        const Reg64 b = ArgGpr(i, 1);
        Label div_zero, div_neg1, done_div;
        w ? c.test(b, b) : c.test(b.cvt32(), b.cvt32());
        c.jz(div_zero, CodeGenerator::T_NEAR);
        if (is_signed) {
            w ? c.cmp(b, ~0u) : c.cmp(b.cvt32(), ~0u);
            c.je(div_neg1, CodeGenerator::T_NEAR);
            w ? c.cqo() : c.cdq();
            w ? c.idiv(b) : c.idiv(b.cvt32());
        } else {
            c.xor_(edx, edx);
            w ? c.div(b) : c.div(b.cvt32());
        }
        c.L(done_div);
        if (is_signed) {
            deferred.push_back([this, div_neg1, done_div, w, b]() mutable {
                c.L(div_neg1);
                if (w) {
                    c.mov(rdx, static_cast<u64>(INT64_MIN));
                    c.cmp(rax, rdx);
                } else {
                    c.cmp(eax, static_cast<u32>(INT32_MIN));
                }
                c.je(done_div, CodeGenerator::T_NEAR);  // rax already holds INT_MIN
                w ? c.cqo() : c.cdq();
                w ? c.idiv(b) : c.idiv(b.cvt32());
                c.jmp(done_div, CodeGenerator::T_NEAR);
            });
        }
        deferred.push_back([this, div_zero, done_div]() mutable {
            c.L(div_zero);
            c.xor_(eax, eax);
            c.jmp(done_div, CodeGenerator::T_NEAR);
        });
        gpr_owner[2] = kFree;
        gpr_owner[0] = static_cast<int>(g);
        L(g).gpr = 0;
        L(g).defined = true;
        break;
    }
    case Op::ReplicateBit32: case Op::ReplicateBit64: {
        const u32 bits = w ? 64 : 32;
        const u32 bit = static_cast<u32>(Imm(i, 1)) & (bits - 1);
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        if (bit < bits - 1) {
            c.shl(d_, bits - 1 - bit);
        }
        c.sar(d_, bits - 1);
        break;
    }
    case Op::RotateRightMasked32: case Op::RotateRightMasked64: {
        EvictGpr(1);
        gpr_owner[1] = kScratchOwner;
        locked_gpr |= 1u << 1;
        {
            const Reg64 s = ArgGpr(i, 1);
            c.mov(ecx, s.cvt32());
            if (gpr_owner[s.getIdx()] == kScratchOwner && s.getIdx() != 1) {
                gpr_owner[s.getIdx()] = kFree;
            }
        }
        locked_gpr = 1u << 1;
        const Reg64 d = DefGpr(g, 0);
        w ? c.ror(d, cl) : c.ror(d.cvt32(), cl);
        break;
    }
    case Op::CRC32Castagnoli8: case Op::CRC32Castagnoli16: case Op::CRC32Castagnoli32: case Op::CRC32Castagnoli64: {
        const Reg64 v = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g, 0);
        c.mov(d.cvt32(), d.cvt32());
        switch (static_cast<Op>(o)) {
        case Op::CRC32Castagnoli8: c.crc32(d.cvt32(), v.cvt8()); break;
        case Op::CRC32Castagnoli16: c.crc32(d.cvt32(), v.cvt16()); break;
        case Op::CRC32Castagnoli32: c.crc32(d.cvt32(), v.cvt32()); break;
        default: c.crc32(d, v); break;
        }
        break;
    }
    case Op::CRC32ISO8: case Op::CRC32ISO16: case Op::CRC32ISO32: case Op::CRC32ISO64: {
        const int nbits = o == O(Op::CRC32ISO8) ? 8 : o == O(Op::CRC32ISO16) ? 16 : o == O(Op::CRC32ISO32) ? 32 : 64;
        const bool same_arg = i.args[0].kind == 1 && i.args[1].kind == 1 && Ref(i, 0) == Ref(i, 1);
        const Reg64 v = ArgGpr(i, 1);
        const Reg64 d = (nbits == 64 && same_arg) ? DefGpr(g) : DefGpr(g, 0);
        if (nbits == 64 && same_arg) {
            c.mov(d.cvt32(), v.cvt32());
        }
        const Reg64 tbl = ScratchGpr();
        const Reg64 tmp = ScratchGpr();
        c.mov(tbl, qword[r15 + kStCrc32Table]);
        if (nbits == 8) {
            c.mov(tmp.cvt32(), d.cvt32());
            c.xor_(tmp.cvt32(), v.cvt32());
            c.movzx(tmp.cvt32(), tmp.cvt8());
            c.shr(d.cvt32(), 8);
            c.xor_(d.cvt32(), dword[tbl + tmp * 4]);
        } else if (nbits == 16) {
            c.mov(tmp.cvt32(), d.cvt32());
            c.xor_(tmp.cvt32(), v.cvt32());
            const Xmm xm = ScratchXmm();
            c.vmovd(xm, tmp.cvt32());
            c.shr(d.cvt32(), 16);
            c.movzx(tmp.cvt32(), tmp.cvt8());
            c.xor_(d.cvt32(), dword[tbl + tmp * 4 + 1024]);
            c.vpextrb(tmp.cvt32(), xm, 1);
            c.xor_(d.cvt32(), dword[tbl + tmp * 4]);
        } else {
            const Xmm xm = ScratchXmm();
            const auto slice4 = [&]() {
                c.vmovd(xm, d.cvt32());
                c.movzx(tmp.cvt32(), d.cvt8());
                c.mov(d.cvt32(), dword[tbl + tmp * 4 + 3072]);
                c.vpextrb(tmp.cvt32(), xm, 1);
                c.xor_(d.cvt32(), dword[tbl + tmp * 4 + 2048]);
                c.vpextrb(tmp.cvt32(), xm, 2);
                c.xor_(d.cvt32(), dword[tbl + tmp * 4 + 1024]);
                c.vpextrb(tmp.cvt32(), xm, 3);
                c.xor_(d.cvt32(), dword[tbl + tmp * 4]);
            };
            c.xor_(d.cvt32(), v.cvt32());
            slice4();
            if (nbits == 64) {
                c.mov(tmp, v);
                c.shr(tmp, 32);
                c.xor_(d.cvt32(), tmp.cvt32());
                slice4();
            }
        }
        break;
    }
    case Op::LogicalShiftLeft32: case Op::LogicalShiftLeft64: case Op::LogicalShiftRight32: case Op::LogicalShiftRight64:
    case Op::ArithmeticShiftRight32: case Op::ArithmeticShiftRight64: case Op::RotateRight32: case Op::RotateRight64: {
        if (!pseudo_of[Pos(g)].empty()) {
            return Fail("carry out of a shift");
        }
        if (!IsImm(i, 1)) {
            return Fail("shift by register");
        }
        const u32 bits = w ? 64 : 32;
        const u32 s = static_cast<u32>(Imm(i, 1) & 0xFF);
        if (o == O(Op::RotateRight32) || o == O(Op::RotateRight64)) {
            const Reg64 a = ArgGpr(i, 0);
            const Reg64 d = DefGpr(g);
            const u8 count = static_cast<u8>(s % bits);
            w ? c.rorx(d, a, count) : c.rorx(d.cvt32(), a.cvt32(), count);
            break;
        }
        if ((o == O(Op::LogicalShiftLeft32) || o == O(Op::LogicalShiftLeft64)) && s >= 1 && s <= 3 && i.args[0].kind == 1) {
            const u32 a0 = Ref(i, 0);
            const Loc& l0 = L(a0);
            const bool can_reuse0 = def_pin[Pos(g)] < 0 && l0.gpr >= 0 && !l0.alias && last[a0 - base] == Pos(g) &&
                                    gpr_owner[l0.gpr] == static_cast<int>(a0);
            if (!can_reuse0) {
                const Reg64 a = ValGpr(a0);
                const Reg64 d = DefGpr(g);
                if (s == 1) {
                    w ? c.lea(d, ptr[a + a]) : c.lea(d.cvt32(), ptr[a + a]);
                } else {
                    const int sc = 1 << s;
                    w ? c.lea(d, ptr[a * sc]) : c.lea(d.cvt32(), ptr[a * sc]);
                }
                break;
            }
        }
        const Reg64 d = DefGpr(g, 0);
        const Reg d_ = w ? static_cast<const Reg&>(d) : static_cast<const Reg&>(d.cvt32());
        switch (static_cast<Op>(o)) {
        case Op::LogicalShiftLeft32: case Op::LogicalShiftLeft64:
            s >= bits ? c.xor_(d.cvt32(), d.cvt32()) : c.shl(d_, s);
            break;
        case Op::LogicalShiftRight32: case Op::LogicalShiftRight64:
            s >= bits ? c.xor_(d.cvt32(), d.cvt32()) : c.shr(d_, s);
            break;
        case Op::ArithmeticShiftRight32: case Op::ArithmeticShiftRight64:
            c.sar(d_, std::min(s, bits - 1));
            break;
        default:
            c.ror(d_, s % bits);
            break;
        }
        break;
    }
    case Op::LogicalShiftLeftMasked32: case Op::LogicalShiftLeftMasked64: case Op::LogicalShiftRightMasked32:
    case Op::LogicalShiftRightMasked64: case Op::ArithmeticShiftRightMasked32: case Op::ArithmeticShiftRightMasked64: {
        const Reg64 a = ArgGpr(i, 0);
        const Reg64 s = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g);
        const bool left = o == O(Op::LogicalShiftLeftMasked32) || o == O(Op::LogicalShiftLeftMasked64);
        const bool arith = o == O(Op::ArithmeticShiftRightMasked32) || o == O(Op::ArithmeticShiftRightMasked64);
        if (w) {
            left ? c.shlx(d, a, s) : arith ? c.sarx(d, a, s) : c.shrx(d, a, s);
        } else {
            left ? c.shlx(d.cvt32(), a.cvt32(), s.cvt32()) : arith ? c.sarx(d.cvt32(), a.cvt32(), s.cvt32()) : c.shrx(d.cvt32(), a.cvt32(), s.cvt32());
        }
        break;
    }
    case Op::IsZero32: case Op::IsZero64: {
        if (static_cast<s32>(g) == checkbit_fused) {
            break;  // fused directly into CheckBit terminal
        }
        const Reg64 x = ArgGpr(i, 0);
        w ? c.test(x, x) : c.test(x.cvt32(), x.cvt32());
        const Reg64 d = DefGpr(g);
        c.sete(d.cvt8());
        c.movzx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::TestBit: {
        if (static_cast<s32>(g) == checkbit_fused) {
            break;  // fused directly into CheckBit terminal
        }
        const Reg64 x = ArgGpr(i, 0);
        c.bt(x, static_cast<u8>(Imm(i, 1)));
        const Reg64 d = DefGpr(g);
        c.setc(d.cvt8());
        c.movzx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::LeastSignificantWord: case Op::LeastSignificantHalf: case Op::LeastSignificantByte: {
        DefGpr(g, 0);  // upper bits are don't care
        break;
    }
    case Op::MostSignificantWord: {
        const Reg64 d = DefGpr(g, 0);
        c.shr(d, 32);
        break;
    }
    case Op::MostSignificantBit: {
        const Reg64 d = DefGpr(g, 0);
        w || (I(Ref(i, 0)).type & kU64) ? c.shr(d, 63) : c.shr(d.cvt32(), 31);
        break;
    }
    case Op::ZeroExtendByteToWord: case Op::ZeroExtendByteToLong: {
        if (i.args[0].kind == 1) {
            const u32 r0 = Ref(i, 0);
            if (r0 >= base && r0 < base + zext_bits.size() && zext_bits[r0 - base] <= 8) {
                DefGpr(g, 0);
                break;
            }
        }
        const Reg64 d = DefGpr(g, 0);
        c.movzx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::ZeroExtendHalfToWord: case Op::ZeroExtendHalfToLong: {
        if (i.args[0].kind == 1) {
            const u32 r0 = Ref(i, 0);
            if (r0 >= base && r0 < base + zext_bits.size() && zext_bits[r0 - base] <= 16) {
                DefGpr(g, 0);
                break;
            }
        }
        const Reg64 d = DefGpr(g, 0);
        c.movzx(d.cvt32(), d.cvt16());
        break;
    }
    case Op::ZeroExtendWordToLong: {
        if (xmm_class[Pos(g)]) {
            if (i.args[0].kind == 1) {
                const u32 r0 = Ref(i, 0);
                if (r0 >= base && r0 < base + xmm_zext_bits.size() && xmm_zext_bits[r0 - base] <= 32) {
                    DefXmm(g, 0);
                    break;
                }
            }
            const Xmm x = ArgXmm(i, 0);
            const Xmm d = DefXmm(g);
            c.vinsertps(d, x, x, 0x0E);
        } else {
            if (i.args[0].kind == 1) {
                const u32 r0 = Ref(i, 0);
                if (r0 >= base && r0 < base + zext_bits.size() && zext_bits[r0 - base] <= 32) {
                    DefGpr(g, 0);
                    break;
                }
            }
            const Reg64 d = DefGpr(g, 0);
            c.mov(d.cvt32(), d.cvt32());
        }
        break;
    }
    case Op::SignExtendByteToWord: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d.cvt32(), d.cvt8());
        break;
    }
    case Op::SignExtendHalfToWord: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d.cvt32(), d.cvt16());
        break;
    }
    case Op::SignExtendByteToLong: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d, d.cvt8());
        break;
    }
    case Op::SignExtendHalfToLong: {
        const Reg64 d = DefGpr(g, 0);
        c.movsx(d, d.cvt16());
        break;
    }
    case Op::SignExtendWordToLong: {
        const Reg64 d = DefGpr(g, 0);
        c.movsxd(d, d.cvt32());
        break;
    }
    case Op::ZeroExtendLongToQuad: {
        if (skip_xmm_zext[Pos(g)]) {
            DefXmm(g, 0);
            break;
        }
        if (IsImm(i, 0)) {
            LoadConstant(DefXmm(g), Imm(i, 0));
            break;
        }
        const Xmm x = ArgXmm(i, 0);  // XMM class or moved
        const Xmm d = DefXmm(g);
        c.vmovq(d, x);
        break;
    }
    case Op::ExtractRegister32: case Op::ExtractRegister64: {
        const u8 lsb = static_cast<u8>(Imm(i, 2));
        if (lsb && i.args[0].kind == 1 && i.args[1].kind == 1 && Ref(i, 0) == Ref(i, 1)) {
            const Reg64 a = ValGpr(Ref(i, 0));
            const Reg64 d = DefGpr(g);
            w ? c.rorx(d, a, lsb) : c.rorx(d.cvt32(), a.cvt32(), lsb);
            break;
        }
        const Reg64 d = DefGpr(g, 0);
        if (lsb != 0) {
            const Reg64 b = ArgGpr(i, 1);
            w ? c.shrd(d, b, lsb) : c.shrd(d.cvt32(), b.cvt32(), lsb);
        } else if (!w) {
            c.mov(d.cvt32(), d.cvt32());  // EXTR W, #0 = Wm: the upper half must be zero
        }
        break;
    }
    case Op::ByteReverseHalf: {
        const Reg64 d = DefGpr(g, 0);
        c.rol(d.cvt16(), 8);
        c.movzx(d.cvt32(), d.cvt16());
        break;
    }
    case Op::ByteReverseWord: case Op::ByteReverseDual: {
        const Reg64 d = DefGpr(g, 0);
        w ? c.bswap(d) : c.bswap(d.cvt32());
        break;
    }
    case Op::CountLeadingZeros32: case Op::CountLeadingZeros64: {
        const Reg64 x = ArgGpr(i, 0);
        const Reg64 d = DefGpr(g);
        w ? c.lzcnt(d, x) : c.lzcnt(d.cvt32(), x.cvt32());
        break;
    }
    case Op::Pack2x32To1x64: {
        const Reg64 hi = ArgGpr(i, 1);
        const Reg64 t = ScratchGpr();
        c.mov(t.cvt32(), hi.cvt32());
        c.shl(t, 32);
        const Reg64 d = DefGpr(g, 0);
        c.mov(d.cvt32(), d.cvt32());
        c.or_(d, t);
        break;
    }
    case Op::MaxSigned32: case Op::MaxSigned64: case Op::MinSigned32: case Op::MinSigned64: case Op::MaxUnsigned32:
    case Op::MaxUnsigned64: case Op::MinUnsigned32: case Op::MinUnsigned64: {
        const Reg64 b = ArgGpr(i, 1);
        const Reg64 d = DefGpr(g, 0);
        w ? c.cmp(d, b) : c.cmp(d.cvt32(), b.cvt32());
        CC cc = kL;
        switch (static_cast<Op>(o)) {
        case Op::MaxSigned32: case Op::MaxSigned64: cc = kL; break;
        case Op::MinSigned32: case Op::MinSigned64: cc = kG; break;
        case Op::MaxUnsigned32: case Op::MaxUnsigned64: cc = kB; break;
        default: cc = kA; break;
        }
        Cmov(cc, d, b);
        break;
    }
    // ---- memory
    case Op::A64ReadMemory8: case Op::A64ReadMemory16: case Op::A64ReadMemory32: case Op::A64ReadMemory64: case Op::A64ReadMemory128: {
        int bytes = 16;
        switch (static_cast<Op>(o)) {
        case Op::A64ReadMemory8: bytes = 1; break;
        case Op::A64ReadMemory16: bytes = 2; break;
        case Op::A64ReadMemory32: bytes = 4; break;
        case Op::A64ReadMemory64: bytes = 8; break;
        default: break;
        }
        if (o == O(Op::A64ReadMemory64) && ldp_pair[Pos(g)].hx >= 0) {
            const LdpPair& lp = ldp_pair[Pos(g)];
            const Reg64 va = ValGpr(lp.base_ref);
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(X(lp.hx), Mem(va, 128, lp.disp1));
            EmitFastmemLoadFallback(trap_off, va, lp.disp1, 16, true, lp.hx);
            Alias(g, lp.hx, true, 0);
            Alias(base + static_cast<u32>(lp.k2), lp.hx, true, 1);
            break;
        }
        if (o == O(Op::A64ReadMemory64) && ldp_mem_pair[Pos(g)].g_lo >= 0) {
            const MemGprPair& mp = ldp_mem_pair[Pos(g)];
            const Reg64 va = ValGpr(mp.base_ref);
            const Xmm tmp = ScratchXmm();
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(tmp, Mem(va, 128, mp.disp1));
            EmitFastmemLoadFallback(trap_off, va, mp.disp1, 16, true, tmp.getIdx());
            if (mp.swap) c.vpshufd(tmp, tmp, 0x4E);
            c.vmovups(ptr[r15 + GprOffset(mp.g_lo)], tmp);
            break;
        }
        const auto [va, disp] = MemOperand(i, bytes, false);
        if (o == O(Op::A64ReadMemory64) && mem64_to_xmm_gpr[Pos(g)] >= 0) {
            const int hx = gpr_xmm_pin[mem64_to_xmm_gpr[Pos(g)]];
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovq(X(hx), Mem(va, 64, disp));
            EmitFastmemLoadFallback(trap_off, va, disp, 8, true, hx);
            Alias(g, hx, true, 0);
            break;
        }
        if (o == O(Op::A64ReadMemory128)) {
            if (direct_pin_q[Pos(g)] >= 0) {
                const Xmm d = X(q_pin[direct_pin_q[Pos(g)]]);
                const u32 trap_off = static_cast<u32>(c.getSize());
                c.vmovups(d, Mem(va, 128, disp));
                EmitFastmemLoadFallback(trap_off, va, disp, 16, true, d.getIdx());
                if (last[Pos(g)] > Pos(g) + 1) {
                    Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
                }
            } else {
                const Xmm d = DefXmm(g);
                const u32 trap_off = static_cast<u32>(c.getSize());
                c.vmovups(d, Mem(va, 128, disp));
                EmitFastmemLoadFallback(trap_off, va, disp, 16, true, d.getIdx());
            }
        } else if (xmm_class[Pos(g)]) {
            const bool to_pin_q = direct_pin_q[Pos(g)] >= 0;
            const Xmm d = to_pin_q ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);
            const u32 trap_off = static_cast<u32>(c.getSize());
            o == O(Op::A64ReadMemory64) ? c.vmovq(d, Mem(va, 64, disp)) : c.vmovd(d, Mem(va, 32, disp));
            EmitFastmemLoadFallback(trap_off, va, disp, bytes, true, d.getIdx());
            if (to_pin_q && last[Pos(g)] > Pos(g) + 1) {
                Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
            }
        } else if (direct_pin_gpr[Pos(g)] >= 0) {
            const Reg64 d = R(gpr_pin[direct_pin_gpr[Pos(g)]]);
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (static_cast<Op>(o)) {
            case Op::A64ReadMemory8: c.movzx(d.cvt32(), Mem(va, 8, disp)); break;
            case Op::A64ReadMemory16: c.movzx(d.cvt32(), Mem(va, 16, disp)); break;
            case Op::A64ReadMemory32: c.mov(d.cvt32(), Mem(va, 32, disp)); break;
            default: c.mov(d, Mem(va, 64, disp)); break;
            }
            EmitFastmemLoadFallback(trap_off, va, disp, bytes, false, d.getIdx());
            if (last[Pos(g)] > Pos(g) + 1) {
                Alias(g, gpr_pin[direct_pin_gpr[Pos(g)]], false);
            }
        } else {
            const Reg64 d = DefGpr(g);
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (static_cast<Op>(o)) {
            case Op::A64ReadMemory8: c.movzx(d.cvt32(), Mem(va, 8, disp)); break;
            case Op::A64ReadMemory16: c.movzx(d.cvt32(), Mem(va, 16, disp)); break;
            case Op::A64ReadMemory32: c.mov(d.cvt32(), Mem(va, 32, disp)); break;
            default: c.mov(d, Mem(va, 64, disp)); break;
            }
            EmitFastmemLoadFallback(trap_off, va, disp, bytes, false, d.getIdx());
        }
        break;
    }
    case Op::A64WriteMemory8: case Op::A64WriteMemory16: case Op::A64WriteMemory32: case Op::A64WriteMemory64: case Op::A64WriteMemory128: {
        if (o == O(Op::A64WriteMemory64) && stp_pair[Pos(g)].hx >= 0) {
            const StpPair& pair = stp_pair[Pos(g)];
            const Reg64 va = ValGpr(pair.base_ref);
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(Mem(va, 128, pair.disp1), X(pair.hx));
            EmitFastmemStoreFallback(trap_off, va, pair.disp1, 16, 1, pair.hx, 0);
            for (int r : kFreeGpr) {
                if (gpr_owner[r] == kScratchOwner && r != va.getIdx()) {
                    gpr_owner[r] = kFree;
                }
            }
            locked_gpr = (gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u;
            StoreTracked(i, va, 16, pair.disp1 + 8);
            break;
        }
        if (o == O(Op::A64WriteMemory64) && stp_mem_pair[Pos(g)].g_lo >= 0) {
            const MemGprPair& mp = stp_mem_pair[Pos(g)];
            const Reg64 va = ValGpr(mp.base_ref);
            const Xmm tmp = ScratchXmm();
            c.vmovups(tmp, ptr[r15 + GprOffset(mp.g_lo)]);
            if (mp.swap) c.vpshufd(tmp, tmp, 0x4E);
            const u32 trap_off = static_cast<u32>(c.getSize());
            c.vmovups(Mem(va, 128, mp.disp1), tmp);
            EmitFastmemStoreFallback(trap_off, va, mp.disp1, 16, 1, tmp.getIdx(), 0);
            for (int r : kFreeGpr) {
                if (gpr_owner[r] == kScratchOwner && r != va.getIdx()) {
                    gpr_owner[r] = kFree;
                }
            }
            locked_gpr = (gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u;
            StoreTracked(i, va, 16, mp.disp1 + 8);
            break;
        }
        const u64 acc = Imm(i, 3);
        int bytes = 16;
        switch (static_cast<Op>(o)) {
        case Op::A64WriteMemory8: bytes = 1; break;
        case Op::A64WriteMemory16: bytes = 2; break;
        case Op::A64WriteMemory32: bytes = 4; break;
        case Op::A64WriteMemory64: bytes = 8; break;
        default: break;
        }
        const auto [va, disp] = MemOperand(i, bytes, true);
        const bool ordered = (acc == 5 || acc == 6);
        const bool vx = i.args[2].kind == 1 &&
                        (bytes == 16 || (bytes == 8 && L(Ref(i, 2)).xmm >= 0) ||
                         (bytes == 4 && L(Ref(i, 2)).xmm >= 0 && L(Ref(i, 2)).xmm_lane == 0));
        if (ordered && bytes <= 8) {
            // ARM64 STLR/ordered scalar store requires full StoreLoad ordering so a subsequent
            // LDAR/load cannot pass this store. x86 xchg [mem], reg has an implicit LOCK prefix
            // and provides full sequential consistency in one instruction; copy into a dead
            // scratch GPR so xchg never overwrites a live/pinned guest register.
            locked_gpr |= 1u << va.getIdx();
            Reg64 tmp = rax;
            if (vx) {
                const Xmm v = ValXmm(Ref(i, 2), bytes <= 8);
                tmp = ScratchGpr();
                if (bytes == 8 && L(Ref(i, 2)).xmm_lane == 1) {
                    c.vpextrq(tmp, v, 1);
                } else if (bytes == 8) {
                    c.vmovq(tmp, v);
                } else {
                    c.vmovd(tmp.cvt32(), v);
                }
            } else if (IsImm(i, 2) && bytes <= 4) {
                const u32 im = static_cast<u32>(Imm(i, 2));
                tmp = ScratchGpr();
                c.mov(tmp.cvt32(), bytes == 1 ? (im & 0xFFu) : bytes == 2 ? (im & 0xFFFFu) : im);
            } else {
                const Reg64 v = ArgGpr(i, 2);
                if (gpr_owner[v.getIdx()] == kScratchOwner && v.getIdx() != va.getIdx()) {
                    tmp = v;
                } else {
                    tmp = ScratchGpr();
                    c.mov(tmp, v);
                }
            }
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (bytes) {
            case 1: c.xchg(Mem(va, 8, disp), tmp.cvt8()); break;
            case 2: c.xchg(Mem(va, 16, disp), tmp.cvt16()); break;
            case 4: c.xchg(Mem(va, 32, disp), tmp.cvt32()); break;
            default: c.xchg(Mem(va, 64, disp), tmp); break;
            }
            EmitFastmemStoreFallback(trap_off, va, disp, bytes, 0, tmp.getIdx(), 0);
        } else if (store_lane_fold[Pos(g)].vec_ref != ~0u) {
            const StoreLaneFold& sf = store_lane_fold[Pos(g)];
            const Xmm v = ValXmm(sf.vec_ref);
            const u32 trap_off = static_cast<u32>(c.getSize());
            if (bytes == 1) {
                c.vpextrb(Mem(va, 8, disp), v, sf.lane);
            } else if (bytes == 2) {
                c.vpextrw(Mem(va, 16, disp), v, sf.lane);
            } else if (bytes == 4) {
                sf.lane == 0 ? c.vmovd(Mem(va, 32, disp), v) : c.vpextrd(Mem(va, 32, disp), v, sf.lane);
            } else {
                sf.lane == 0 ? c.vmovq(Mem(va, 64, disp), v) : c.vpextrq(Mem(va, 64, disp), v, sf.lane);
            }
            EmitFastmemStoreFallback(trap_off, va, disp, bytes, 4, v.getIdx(), static_cast<u64>(sf.lane) * bytes);
        } else if (vx) {
            const Xmm v = ValXmm(Ref(i, 2), bytes <= 8);
            const u32 trap_off = static_cast<u32>(c.getSize());
            if (bytes == 8 && L(Ref(i, 2)).xmm_lane == 1) {
                c.vpextrq(Mem(va, 64, disp), v, 1);
                EmitFastmemStoreFallback(trap_off, va, disp, 8, 2, v.getIdx(), 0);
            } else {
                bytes == 16 ? c.vmovups(Mem(va, 128, disp), v) : bytes == 8 ? c.vmovq(Mem(va, 64, disp), v) : c.vmovd(Mem(va, 32, disp), v);
                EmitFastmemStoreFallback(trap_off, va, disp, bytes, 1, v.getIdx(), 0);
            }
            if (ordered) {
                c.mfence();
            }
        } else if (IsImm(i, 2) && bytes <= 4) {
            const u32 im = static_cast<u32>(Imm(i, 2));
            const u32 trap_off = static_cast<u32>(c.getSize());
            bytes == 1 ? c.mov(Mem(va, 8, disp), im & 0xFF) : bytes == 2 ? c.mov(Mem(va, 16, disp), im & 0xFFFF) : c.mov(Mem(va, 32, disp), im);
            EmitFastmemStoreFallback(trap_off, va, disp, bytes, 3, 0, im);
        } else {
            const Reg64 v = ArgGpr(i, 2);
            const u32 trap_off = static_cast<u32>(c.getSize());
            switch (bytes) {
            case 1: c.mov(Mem(va, 8, disp), v.cvt8()); break;
            case 2: c.mov(Mem(va, 16, disp), v.cvt16()); break;
            case 4: c.mov(Mem(va, 32, disp), v.cvt32()); break;
            default: c.mov(Mem(va, 64, disp), v); break;
            }
            EmitFastmemStoreFallback(trap_off, va, disp, bytes, 0, v.getIdx(), 0);
        }
        // Value v is already written; release non-va scratch GPRs so StoreTracked needs at most 3 GPRs.
        for (int r : kFreeGpr) {
            if (gpr_owner[r] == kScratchOwner && r != va.getIdx()) {
                gpr_owner[r] = kFree;
            }
        }
        locked_gpr = (gpr_owner[va.getIdx()] != kPinned) ? (1u << va.getIdx()) : 0u;
        StoreTracked(i, va, bytes, disp);
        break;
    }
    // ---- scalar floating point (XMM class values, or moved in)
    case Op::FPAdd32: case Op::FPAdd64: case Op::FPSub32: case Op::FPSub64: case Op::FPMul32: case Op::FPMul64: case Op::FPDiv32:
    case Op::FPDiv64: case Op::FPMulAdd32: case Op::FPMulAdd64: case Op::FPMulSub32: case Op::FPMulSub64: {
        const bool wide = w;
        const bool three = o == O(Op::FPMulAdd32) || o == O(Op::FPMulAdd64) || o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64);
        const bool is_sub_fma = o == O(Op::FPMulSub32) || o == O(Op::FPMulSub64);
        const FpMemFold& mf = fp_mem_fold[Pos(g)];
        const auto can_reuse_xmm = [&](int arg) -> bool {
            if (i.args[arg].kind != 1) return false;
            const u32 v = Ref(i, arg);
            const Loc& l = L(v);
            return l.xmm >= 0 && !l.alias && last[v - base] == Pos(g) && xmm_owner[l.xmm] == static_cast<int>(v);
        };
        Xmm d = xmm0;
        if (opts.fast_nan && mf.load_ref != ~0u) {
            const InstRec& li = I(mf.load_ref);
            const auto [va, disp] = MemOperand(li, wide ? 8 : 4, false);
            const Address mem = Mem(va, wide ? 64 : 32, disp);
            if (!three) {
                const int other = 1 - mf.arg_idx;
                const Xmm a = ArgXmm(i, other);
                d = DefXmm(g);
                switch (static_cast<Op>(o)) {
                case Op::FPAdd32: c.vaddss(d, a, mem); break;
                case Op::FPAdd64: c.vaddsd(d, a, mem); break;
                case Op::FPSub32: c.vsubss(d, a, mem); break;
                case Op::FPSub64: c.vsubsd(d, a, mem); break;
                case Op::FPMul32: c.vmulss(d, a, mem); break;
                case Op::FPMul64: c.vmulsd(d, a, mem); break;
                case Op::FPDiv32: c.vdivss(d, a, mem); break;
                default: c.vdivsd(d, a, mem); break;
                }
            } else if (mf.arg_idx == 0) {
                // a in mem: d = ±b*c + [mem] -> vfmadd213*(d=b, c, [mem])
                const int r_arg = can_reuse_xmm(1) ? 1 : (can_reuse_xmm(2) ? 2 : 1);
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm oreg = ArgXmm(i, o_arg);
                d = DefXmm(g, r_arg);
                if (is_sub_fma) {
                    wide ? c.vfnmadd213sd(d, oreg, mem) : c.vfnmadd213ss(d, oreg, mem);
                } else {
                    wide ? c.vfmadd213sd(d, oreg, mem) : c.vfmadd213ss(d, oreg, mem);
                }
            } else {
                // b or c in mem: d = a ± reg*[mem] -> vfmadd231*(d=a, reg, [mem])
                const int o_arg = (mf.arg_idx == 2) ? 1 : 2;
                const Xmm oreg = ArgXmm(i, o_arg);
                d = DefXmm(g, 0);
                if (is_sub_fma) {
                    wide ? c.vfnmadd231sd(d, oreg, mem) : c.vfnmadd231ss(d, oreg, mem);
                } else {
                    wide ? c.vfmadd231sd(d, oreg, mem) : c.vfmadd231ss(d, oreg, mem);
                }
            }
        } else if (opts.fast_nan && three) {
            if (can_reuse_xmm(0)) {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                d = DefXmm(g, 0);
                if (is_sub_fma) {
                    wide ? c.vfnmadd231sd(d, b, cc) : c.vfnmadd231ss(d, b, cc);
                } else {
                    wide ? c.vfmadd231sd(d, b, cc) : c.vfmadd231ss(d, b, cc);
                }
            } else if (can_reuse_xmm(1) || can_reuse_xmm(2)) {
                const int r_arg = can_reuse_xmm(1) ? 1 : 2;
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm a = ArgXmm(i, 0);
                const Xmm oreg = ArgXmm(i, o_arg);
                d = DefXmm(g, r_arg);
                if (is_sub_fma) {
                    wide ? c.vfnmadd213sd(d, oreg, a) : c.vfnmadd213ss(d, oreg, a);
                } else {
                    wide ? c.vfmadd213sd(d, oreg, a) : c.vfmadd213ss(d, oreg, a);
                }
            } else {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                d = DefXmm(g, 0);
                if (is_sub_fma) {
                    wide ? c.vfnmadd231sd(d, b, cc) : c.vfnmadd231ss(d, b, cc);
                } else {
                    wide ? c.vfmadd231sd(d, b, cc) : c.vfmadd231ss(d, b, cc);
                }
            }
        } else {
            const int first = fp_swap[Pos(g)];
            const bool constant = !three && IsImm(i, 1 - first) && Imm(i, 1 - first) != 0;
            if (fma_fz0_used && nan_covered[Pos(g)] && three && !constant) {
                // The upper lanes are those of the register computed in: they were judged from the addend
                const int zero_from = xmm_zext_bits[Pos(g)];
                const auto can_multiply_in = [&](int arg) {
                    return can_reuse_xmm(arg) && xmm_zext_bits[Ref(i, arg) - base] <= zero_from;
                };
                if (can_reuse_xmm(0)) {
                    const Xmm b = ArgXmm(i, 1);
                    const Xmm cc = ArgXmm(i, 2);
                    d = DefXmm(g, 0);
                    if (is_sub_fma) wide ? c.vfnmadd231sd(d, b, cc) : c.vfnmadd231ss(d, b, cc);
                    else wide ? c.vfmadd231sd(d, b, cc) : c.vfmadd231ss(d, b, cc);
                } else if (can_multiply_in(1) || can_multiply_in(2)) {
                    const int r_arg = can_multiply_in(1) ? 1 : 2;
                    const int o_arg = (r_arg == 1) ? 2 : 1;
                    const Xmm a = ArgXmm(i, 0);
                    const Xmm oreg = ArgXmm(i, o_arg);
                    d = DefXmm(g, r_arg);
                    if (is_sub_fma) wide ? c.vfnmadd213sd(d, oreg, a) : c.vfnmadd213ss(d, oreg, a);
                    else wide ? c.vfmadd213sd(d, oreg, a) : c.vfmadd213ss(d, oreg, a);
                } else {
                    const Xmm a = ArgXmm(i, 0);
                    const Xmm b = ArgXmm(i, 1);
                    const Xmm cc = ArgXmm(i, 2);
                    d = DefXmm(g);
                    c.vmovaps(d, a);
                    if (is_sub_fma) wide ? c.vfnmadd231sd(d, b, cc) : c.vfnmadd231ss(d, b, cc);
                    else wide ? c.vfmadd231sd(d, b, cc) : c.vfmadd231ss(d, b, cc);
                }
            } else {
            const Xmm a = ArgXmm(i, first);
            const Xmm b = constant ? a : ArgXmm(i, 1 - first);
            const Xmm cc = three ? ArgXmm(i, 2) : b;
            const bool to_pin = direct_pin_q[Pos(g)] >= 0 && !three && opts.fast_nan;
            d = to_pin ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);  // operands stay intact for the NaN path
            const auto two = [this, o, d, a](const Xbyak::Operand& second) {
                switch (static_cast<Op>(o)) {
                case Op::FPAdd32: c.vaddss(d, a, second); break;
                case Op::FPAdd64: c.vaddsd(d, a, second); break;
                case Op::FPSub32: c.vsubss(d, a, second); break;
                case Op::FPSub64: c.vsubsd(d, a, second); break;
                case Op::FPMul32: c.vmulss(d, a, second); break;
                case Op::FPMul64: c.vmulsd(d, a, second); break;
                case Op::FPDiv32: c.vdivss(d, a, second); break;
                default: c.vdivsd(d, a, second); break;
                }
            };
            const auto emit = [this, o, d, a, b, cc, three, two, constant, wide, imm = constant ? Imm(i, 1 - first) : 0] {
                if (constant) {
                    EmitWithConstant(imm, [=, this](const Label& at) { two(wide ? qword[rip + at] : dword[rip + at]); });
                    return;
                }
                if (!three) {
                    two(b);
                    return;
                }
                c.vmovaps(d, a);
                switch (static_cast<Op>(o)) {
                case Op::FPMulAdd32: c.vfmadd231ss(d, b, cc); break;
                case Op::FPMulAdd64: c.vfmadd231sd(d, b, cc); break;
                case Op::FPMulSub32: c.vfnmadd231ss(d, b, cc); break;
                default: c.vfnmadd231sd(d, b, cc); break;
                }
            };
            emit();
            if (to_pin && last[Pos(g)] > Pos(g) + 1) {
                Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
            }
            if (!opts.fast_nan) {
                if (three) {
                    if (fma_fz0_used) {
                        if (!nan_covered[Pos(g)]) {
                            // FPCR == 0 guaranteed by entry guard: x86 vfmadd is bit-exact for all non-NaN results.
                            Label cold, back;
                            wide ? c.vucomisd(d, d) : c.vucomiss(d, d);
                            c.jp(cold, CodeGenerator::T_NEAR);
                            c.L(back);
                            FpCold(cold, back, {a.getIdx(), b.getIdx(), cc.getIdx()}, d.getIdx(), wide ? 2 : 1,
                                   FpHelper::Info(is_sub_fma ? FpHelper::kMulSub : FpHelper::kMulAdd, wide ? 64 : 32, true) | FpHelper::kHostResult,
                                   PrepareNanReplay(g, emit));
                        }
                    } else {
                        // Under FPCR.FZ=1, ARM64 flushes tininess BEFORE rounding whereas x86 vfmadd
                        // flushes AFTER rounding (observable when |d| == FLT_MIN / DBL_MIN). Route both
                        // NaN and |d| == smallest_normal to FpHelper::kMulAdd / kMulSub: both set ZF here.
                        const Xmm t = ScratchXmm();
                        Label cold, back;
                        if (wide) {
                            needs_fma_const64 = true;
                            c.vandpd(t, d, ptr[rip + const_fma_abs64]);
                            c.vucomisd(t, qword[rip + const_fma_min64]);
                        } else {
                            needs_fma_const32 = true;
                            c.vandps(t, d, ptr[rip + const_fma_abs32]);
                            c.vucomiss(t, dword[rip + const_fma_min32]);
                        }
                        c.je(cold, CodeGenerator::T_NEAR);
                        c.L(back);
                        FpCold(cold, back, {a.getIdx(), b.getIdx(), cc.getIdx()}, d.getIdx(), wide ? 2 : 1,
                               FpHelper::Info(is_sub_fma ? FpHelper::kMulSub : FpHelper::kMulAdd, wide ? 64 : 32, true) | FpHelper::kHostResult,
                               PrepareNanReplay(g, emit));
                    }
                } else {
                    NanFixScalar(g, d, wide, 2, emit);
                }
            }
            }
        }
        if (!xmm_class[Pos(g)]) {  // the integer view is wanted: keep it in a GPR
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPCompare32: case Op::FPCompare64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        if (!arm_flags[Pos(g)]) {
            const Reg64 d = DefGpr(g);
            const bool in_rax = d.getIdx() == rax.getIdx();
            const bool keep_rax = !in_rax && (gpr_owner[0] != kFree || (locked_gpr & 1u));
            const Reg64 saved = keep_rax ? ScratchGpr() : rax;
            if (keep_rax) c.mov(saved, rax);
            EmitFpCompare(g, o == O(Op::FPCompare64), a, b);
            c.mov(eax, kHostFloat);
            c.lahf();
            if (!in_rax) c.mov(d.cvt32(), eax);
            if (keep_rax) c.mov(rax, saved);
            break;
        }
        EmitFpCompare(g, o == O(Op::FPCompare64), a, b);
        const Reg64 d = DefGpr(g);
        const Reg64 t = ScratchGpr();
        c.mov(d.cvt32(), 0x20000000u);  // GT: C=1
        c.mov(t.cvt32(), 0x60000000u);  // EQ: Z=1, C=1
        c.cmove(d.cvt32(), t.cvt32());
        c.mov(t.cvt32(), 0x80000000u);  // LT: N=1
        c.cmovb(d.cvt32(), t.cvt32());
        c.mov(t.cvt32(), 0x30000000u);  // Unordered: C=1, V=1
        c.cmovp(d.cvt32(), t.cvt32());
        break;
    }
    case Op::FPNeg32: case Op::FPNeg64: case Op::FPAbs32: case Op::FPAbs64: {
        const bool is_neg = o == O(Op::FPNeg32) || o == O(Op::FPNeg64);
        const bool is_64 = o == O(Op::FPNeg64) || o == O(Op::FPAbs64);
        const u64 mask = is_64 ? (is_neg ? 0x8000000000000000ull : 0x7FFFFFFFFFFFFFFFull)
                               : (is_neg ? 0x80000000ull : 0x7FFFFFFFull);
        if (xmm_class[Pos(g)]) {
            const Xmm x = ArgXmm(i, 0);
            const bool to_pin = direct_pin_q[Pos(g)] >= 0;
            const Xmm d = to_pin ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);
            if (is_neg) {
                if (is_64) {
                    needs_fp_sneg64 = true;
                    c.vxorpd(d, x, ptr[rip + const_fp_sneg64]);
                } else {
                    needs_fp_sneg32 = true;
                    c.vxorps(d, x, ptr[rip + const_fp_sneg32]);
                }
            } else {
                if (is_64) {
                    needs_fp_sabs64 = true;
                    c.vandpd(d, x, ptr[rip + const_fp_sabs64]);
                } else {
                    needs_fp_sabs32 = true;
                    c.vandps(d, x, ptr[rip + const_fp_sabs32]);
                }
            }
            if (to_pin && last[Pos(g)] > Pos(g) + 1) {
                Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
            }
        } else {
            const Reg64 d = DefGpr(g, 0);
            if (is_64) {
                const Reg64 t = ScratchGpr();
                c.mov(t, mask);
                is_neg ? c.xor_(d, t) : c.and_(d, t);
            } else {
                is_neg ? c.xor_(d.cvt32(), static_cast<u32>(mask)) : c.and_(d.cvt32(), static_cast<u32>(mask));
            }
        }
        break;
    }
    case Op::FPRecipEstimate32: {
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        {
            // Exact ARMv8 FRECPE inline fast path for normal input & normal result (biased exp in [1, 252]):
            // 1.0f / ((x & 0xFFFF8000) | 0x4000), rounded half-up to 8 mantissa bits. Zero exceptions/FZ impact.
            const Reg64 t = ScratchGpr();
            const Xmm v = ScratchXmm();
            Label cold, back;
            c.vmovd(t.cvt32(), x);
            c.and_(t.cvt32(), 0x7F800000u);
            c.sub(t.cvt32(), 0x00800000u);
            c.cmp(t.cvt32(), 0x7D800000u);  // 0x7E000000 - 0x00800000
            c.ja(cold, CodeGenerator::T_NEAR);
            c.vmovd(t.cvt32(), x);
            c.and_(t.cvt32(), 0xFFFF8000u);
            c.or_(t.cvt32(), 0x00004000u);
            c.vmovd(v, t.cvt32());
            c.mov(t.cvt32(), 0x3F800000u);  // 1.0f
            c.vmovd(d, t.cvt32());
            c.vdivss(d, d, v);
            c.vmovd(t.cvt32(), d);
            c.add(t.cvt32(), 0x00004000u);
            c.and_(t.cvt32(), 0xFFFF8000u);
            c.vmovd(d, t.cvt32());
            c.L(back);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), 1, FpHelper::Info(FpHelper::kRecipEst, 32, true));
        }
        if (!xmm_class[Pos(g)]) {
            locked_gpr = 0;
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPRSqrtEstimate32: case Op::FPRSqrtEstimate64: {
        const bool wide = o == O(Op::FPRSqrtEstimate64);
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        {
            // Exact ARMv8 FRSQRTE inline fast path for positive normals (exp in [1, 254] / [1, 2046]):
            // 1.0 / sqrt((x & mask) | bit), rounded half-up to 8 mantissa bits. Zero exceptions/FZ impact.
            const Reg64 t = ScratchGpr();
            const Xmm v = ScratchXmm();
            Label cold, back;
            if (wide) {
                const Reg64 m = ScratchGpr();
                c.vmovq(t, x);
                c.mov(m, 0x0010000000000000ull);
                c.sub(t, m);
                c.mov(m, 0x7FDFFFFFFFFFFFFFull);  // 0x7FEFFFFFFFFFFFFF - 0x0010000000000000
                c.cmp(t, m);
                c.ja(cold, CodeGenerator::T_NEAR);
                c.vmovq(t, x);
                c.mov(m, 0xFFFFF00000000000ull);
                c.and_(t, m);
                c.mov(m, 0x0000100000000000ull);
                c.or_(t, m);
                c.vmovq(v, t);
                c.vsqrtsd(v, v, v);
                c.mov(t, 0x3FF0000000000000ull);  // 1.0
                c.vmovq(d, t);
                c.vdivsd(d, d, v);
                c.vmovq(t, d);
                c.mov(m, 0x0000080000000000ull);
                c.add(t, m);
                c.mov(m, 0xFFFFF00000000000ull);
                c.and_(t, m);
                c.vmovq(d, t);
            } else {
                c.vmovd(t.cvt32(), x);
                c.sub(t.cvt32(), 0x00800000u);
                c.cmp(t.cvt32(), 0x7EFFFFFFu);  // 0x7F7FFFFF - 0x00800000
                c.ja(cold, CodeGenerator::T_NEAR);
                c.vmovd(t.cvt32(), x);
                c.and_(t.cvt32(), 0xFFFF8000u);
                c.or_(t.cvt32(), 0x00008000u);
                c.vmovd(v, t.cvt32());
                c.vsqrtss(v, v, v);
                c.mov(t.cvt32(), 0x3F800000u);  // 1.0f
                c.vmovd(d, t.cvt32());
                c.vdivss(d, d, v);
                c.vmovd(t.cvt32(), d);
                c.add(t.cvt32(), 0x00004000u);
                c.and_(t.cvt32(), 0xFFFF8000u);
                c.vmovd(d, t.cvt32());
            }
            c.L(back);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), wide ? 2 : 1, FpHelper::Info(FpHelper::kRSqrtEst, wide ? 64 : 32, true));
        }
        if (!xmm_class[Pos(g)]) {
            locked_gpr = 0;
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPVectorRoundInt32: case Op::FPVectorRoundInt64:
    case Op::FPRoundInt32: case Op::FPRoundInt64: {
        const bool vec = o == O(Op::FPVectorRoundInt32) || o == O(Op::FPVectorRoundInt64);
        const bool wide = o == O(Op::FPRoundInt64) || o == O(Op::FPVectorRoundInt64);
        const u32 rounding = static_cast<u32>(Imm(i, 1));
        static const u8 mode[4] = {0, 2, 1, 3};  // nearest, +inf, -inf, towards zero
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (rounding == static_cast<u32>(Dynarmic::FP::RoundingMode::ToNearest_TieAwayFromZero)) {
            // trunc(x + copysign(h, x)) with h the largest value below 0.5: 0.5 itself would round the
            // value just under a half up
            const Xmm sign = ScratchXmm();
            const Reg64 half = ScratchGpr();
            if (wide) {
                c.mov(half, 0x3FDFFFFFFFFFFFFFull);
                c.vmovq(d, half);
                if (vec) c.vpunpcklqdq(d, d, d);
                c.vpcmpeqd(sign, sign, sign);
                c.vpsllq(sign, sign, 63);
            } else {
                c.mov(half.cvt32(), 0x3EFFFFFFu);
                c.vmovd(d, half.cvt32());
                if (vec) c.vpshufd(d, d, 0);
                c.vpcmpeqd(sign, sign, sign);
                c.vpslld(sign, sign, 31);
            }
            c.vandps(sign, sign, x);
            c.vorps(d, d, sign);
            if (vec) {
                wide ? c.vaddpd(d, d, x) : c.vaddps(d, d, x);
                wide ? c.vroundpd(d, d, 3) : c.vroundps(d, d, 3);
            } else {
                wide ? c.vaddsd(d, d, x) : c.vaddss(d, d, x);
                wide ? c.vroundsd(d, d, d, 3) : c.vroundss(d, d, d, 3);
            }
        } else if (rounding >= 4) {
            Label cold, back;
            c.jmp(cold, CodeGenerator::T_NEAR);
            c.L(back);
            const u64 info = FpHelper::Info(FpHelper::kRoundInt, wide ? 64 : 32, !vec) |
                             (u64{rounding} << FpHelper::kRoundShift) | (Imm(i, 2) << FpHelper::kFbitsShift);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), vec ? 0 : wide ? 2 : 1, info);
        } else if (vec) {
            wide ? c.vroundpd(d, x, mode[rounding]) : c.vroundps(d, x, mode[rounding]);
        } else {
            wide ? c.vroundsd(d, x, x, mode[rounding]) : c.vroundss(d, x, x, mode[rounding]);
        }
        if (!vec && !xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPSqrt32: case Op::FPSqrt64: {
        const bool wide = o == O(Op::FPSqrt64);
        const Xmm x = ArgXmm(i, 0);
        const bool to_pin = direct_pin_q[Pos(g)] >= 0 && opts.fast_nan;
        const Xmm d = to_pin ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);
        const auto emit = [this, wide, d, x] { wide ? c.vsqrtsd(d, x, x) : c.vsqrtss(d, x, x); };
        emit();
        if (to_pin && last[Pos(g)] > Pos(g) + 1) {
            Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
        }
        if (!opts.fast_nan) {
            NanFixScalar(g, d, wide, 1, emit);
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPMin32: case Op::FPMin64: case Op::FPMax32: case Op::FPMax64:
    case Op::FPMinNumeric32: case Op::FPMinNumeric64: case Op::FPMaxNumeric32: case Op::FPMaxNumeric64: {
        const bool wide = o == O(Op::FPMin64) || o == O(Op::FPMax64) || o == O(Op::FPMinNumeric64) || o == O(Op::FPMaxNumeric64);
        const bool is_max = o == O(Op::FPMax32) || o == O(Op::FPMax64) || o == O(Op::FPMaxNumeric32) || o == O(Op::FPMaxNumeric64);
        const bool numeric = o == O(Op::FPMinNumeric32) || o == O(Op::FPMinNumeric64) || o == O(Op::FPMaxNumeric32) ||
                             o == O(Op::FPMaxNumeric64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm eq = ScratchXmm();
        const Xmm z = ScratchXmm();  // before the first jump to cold: an allocation may spill
        const Xmm d = DefXmm(g);
        Label cold, back;
        wide ? c.vucomisd(a, b) : c.vucomiss(a, b);
        c.jp(cold, CodeGenerator::T_NEAR);  // a NaN operand: ARM NaN rules
        if (is_max) {
            wide ? c.vmaxsd(d, a, b) : c.vmaxss(d, a, b);
        } else {
            wide ? c.vminsd(d, a, b) : c.vminss(d, a, b);
        }
        // equal operands (+0 and -0): max ands the bits, min ors them
        wide ? c.vcmpeqsd(eq, a, b) : c.vcmpeqss(eq, a, b);
        is_max ? c.vandps(z, a, b) : c.vorps(z, a, b);
        c.vblendvps(d, d, z, eq);
        // Under FPCR.FZ (MXCSR DAZ+FTZ=1), multiply by 1.0 to flush a surviving denormal operand
        // while preserving sign; bit-exact no-op under FPCR=0.
        if (wide) {
            c.vpcmpeqq(z, z, z);
            c.vpsrlq(z, z, 54);
            c.vpsllq(z, z, 52);
            c.vmulsd(d, d, z);
        } else {
            c.vpcmpeqd(z, z, z);
            c.vpsrld(z, z, 25);
            c.vpslld(z, z, 23);
            c.vmulss(d, d, z);
        }
        c.L(back);
        FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), wide ? 2 : 1,
               FpHelper::Info(static_cast<FpHelper::Op>(is_max ? (numeric ? FpHelper::kMaxNum : FpHelper::kMax)
                                                               : (numeric ? FpHelper::kMinNum : FpHelper::kMin)),
                              wide ? 64 : 32, true));
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPDoubleToSingle: case Op::FPSingleToDouble: {
        const Xmm x = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        const u32 conv_rounding = o == O(Op::FPDoubleToSingle) && i.nargs > 1 ? static_cast<u32>(Imm(i, 1)) : 0;
        if (conv_rounding != 0) {
            Label cold, back;
            c.jmp(cold, CodeGenerator::T_NEAR);
            c.L(back);
            FpCold(cold, back, {x.getIdx()}, d.getIdx(), 1,
                   FpHelper::Info(FpHelper::kDoubleToSingle, 64, true) | (u64{conv_rounding} << FpHelper::kRoundShift));
        } else {
            o == O(Op::FPDoubleToSingle) ? c.vcvtsd2ss(d, x, x) : c.vcvtss2sd(d, x, x);
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            o == O(Op::FPDoubleToSingle) ? c.vmovd(r.cvt32(), d) : c.vmovq(r, d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPFixedU32ToSingle: case Op::FPFixedS32ToSingle:
    case Op::FPFixedU32ToDouble: case Op::FPFixedS32ToDouble:
    case Op::FPFixedU64ToSingle: case Op::FPFixedS64ToSingle:
    case Op::FPFixedU64ToDouble: case Op::FPFixedS64ToDouble: {
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const bool to_dbl = o == O(Op::FPFixedU32ToDouble) || o == O(Op::FPFixedS32ToDouble) ||
                            o == O(Op::FPFixedU64ToDouble) || o == O(Op::FPFixedS64ToDouble);
        const bool is_u = o == O(Op::FPFixedU32ToSingle) || o == O(Op::FPFixedU32ToDouble) ||
                          o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedU64ToDouble);
        const bool src64 = o == O(Op::FPFixedU64ToSingle) || o == O(Op::FPFixedS64ToSingle) ||
                           o == O(Op::FPFixedU64ToDouble) || o == O(Op::FPFixedS64ToDouble);
        const Reg64 x = ArgGpr(i, 0);
        const Reg64 t = ScratchGpr();
        const Xmm d = DefXmm(g);
        c.vxorps(d, d, d);
        if (!src64) {
            if (is_u) {
                c.mov(t.cvt32(), x.cvt32());
                to_dbl ? c.vcvtsi2sd(d, d, t) : c.vcvtsi2ss(d, d, t);
            } else {
                to_dbl ? c.vcvtsi2sd(d, d, x.cvt32()) : c.vcvtsi2ss(d, d, x.cvt32());
            }
        } else if (!is_u) {
            to_dbl ? c.vcvtsi2sd(d, d, x) : c.vcvtsi2ss(d, d, x);
        } else {
            // Unsigned 64-bit -> float/double: allocate scratch before branching so any eviction runs on both paths.
            const Reg64 t2 = ScratchGpr();
            Label big_u, done_u;
            c.test(x, x);
            {
                ScopedInternalBranch branch_guard(internal_branch_depth);
                c.js(big_u, CodeGenerator::T_AUTO);
            to_dbl ? c.vcvtsi2sd(d, d, x) : c.vcvtsi2ss(d, d, x);
            c.jmp(done_u, CodeGenerator::T_AUTO);
            c.L(big_u);
            c.mov(t, x);
            c.mov(t2, x);
            c.shr(t, 1);
            c.and_(t2.cvt32(), 1);
            c.or_(t, t2);
            to_dbl ? c.vcvtsi2sd(d, d, t) : c.vcvtsi2ss(d, d, t);
            to_dbl ? c.vaddsd(d, d, d) : c.vaddss(d, d, d);
            }
            c.L(done_u);
        }
        if (fbits != 0) {
            const Xmm k = ScratchXmm();
            if (to_dbl) {
                const double s = std::ldexp(1.0, -static_cast<int>(fbits));
                u64 bits;
                std::memcpy(&bits, &s, 8);
                c.mov(t, bits);
                c.vmovq(k, t);
                c.vmulsd(d, d, k);
            } else {
                const float s = std::ldexp(1.0f, -static_cast<int>(fbits));
                u32 bits;
                std::memcpy(&bits, &s, 4);
                c.mov(t.cvt32(), bits);
                c.vmovd(k, t.cvt32());
                c.vmulss(d, d, k);
            }
        }
        if (!xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            to_dbl ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPSingleToFixedS32: case Op::FPSingleToFixedS64: case Op::FPSingleToFixedU32: case Op::FPSingleToFixedU64:
    case Op::FPDoubleToFixedS32: case Op::FPDoubleToFixedS64: case Op::FPDoubleToFixedU32: case Op::FPDoubleToFixedU64: {
        // Inline when the 64-bit truncation is exact and in range; NaN, out of range, ties away from
        // zero go to the helper (FP::FPToFixed: saturation, NaN -> 0)
        const bool from_dbl = o == O(Op::FPDoubleToFixedS32) || o == O(Op::FPDoubleToFixedS64) ||
                              o == O(Op::FPDoubleToFixedU32) || o == O(Op::FPDoubleToFixedU64);
        const bool dst64 = o == O(Op::FPSingleToFixedS64) || o == O(Op::FPSingleToFixedU64) ||
                           o == O(Op::FPDoubleToFixedS64) || o == O(Op::FPDoubleToFixedU64);
        const bool is_u = o == O(Op::FPSingleToFixedU32) || o == O(Op::FPSingleToFixedU64) ||
                          o == O(Op::FPDoubleToFixedU32) || o == O(Op::FPDoubleToFixedU64);
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const u32 rounding = static_cast<u32>(Imm(i, 2));
        const Xmm x0 = ArgXmm(i, 0);
        const bool as_is = fbits == 0 && rounding == 3;
        const Xmm x = as_is ? x0 : ScratchXmm();
        const Reg64 t = ScratchGpr();
        const Reg64 d = DefGpr(g);
        Label cold, back;
        if (rounding > 3) {
            c.jmp(cold, CodeGenerator::T_NEAR);
        } else {
            if (!as_is) c.vmovaps(x, x0);
            if (fbits != 0) {
                const Xmm k = ScratchXmm();
                if (from_dbl) {
                    const double sc = std::ldexp(1.0, static_cast<int>(fbits));
                    u64 bits;
                    std::memcpy(&bits, &sc, 8);
                    c.mov(t, bits);
                    c.vmovq(k, t);
                    c.vmulsd(x, x, k);
                } else {
                    const float sc = std::ldexp(1.0f, static_cast<int>(fbits));
                    u32 bits;
                    std::memcpy(&bits, &sc, 4);
                    c.mov(t.cvt32(), bits);
                    c.vmovd(k, t.cvt32());
                    c.vmulss(x, x, k);
                }
            }
            if (rounding != 3) {
                static const u8 mode[3] = {0, 2, 1};  // nearest, +inf, -inf
                from_dbl ? c.vroundsd(x, x, x, mode[rounding]) : c.vroundss(x, x, x, mode[rounding]);
            }
            // NaN / overflow: INT32_MIN or INT64_MIN, the only value whose decrement overflows
            if (!dst64 && !is_u) {
                from_dbl ? c.vcvttsd2si(d.cvt32(), x) : c.vcvttss2si(d.cvt32(), x);
                c.cmp(d.cvt32(), 1);
                c.jo(cold, CodeGenerator::T_NEAR);
            } else {
                from_dbl ? c.vcvttsd2si(d, x) : c.vcvttss2si(d, x);
                if (!is_u) {
                    c.cmp(d, 1);
                    c.jo(cold, CodeGenerator::T_NEAR);
                } else if (!dst64) {
                    c.mov(t.cvt32(), d.cvt32());
                    c.cmp(t, d);
                    c.jne(cold, CodeGenerator::T_NEAR);
                } else {
                    c.test(d, d);
                    c.js(cold, CodeGenerator::T_NEAR);
                }
            }
        }
        c.L(back);
        FpCold(cold, back, {x0.getIdx()}, d.getIdx(), 3,
               FpHelper::Info(FpHelper::kToFixed, from_dbl ? 64 : 32, true) | (u64{fbits} << FpHelper::kFbitsShift) |
                   (u64{rounding} << FpHelper::kRoundShift) | (is_u ? FpHelper::kUnsigned : 0) | (dst64 ? FpHelper::kDst64 : 0));
        break;
    }
    // ---- vectors
    case Op::ZeroVector:
        break;  // materialized on demand via is_zero_vec
    case Op::VectorGetElement8: case Op::VectorGetElement16: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm v = ArgXmm(i, 0);
        const Reg64 d = DefGpr(g);
        o == O(Op::VectorGetElement8) ? c.vpextrb(d.cvt32(), v, lane) : c.vpextrw(d.cvt32(), v, lane);
        break;
    }
    case Op::VectorSetElement8: case Op::VectorSetElement16: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Reg64 x = ArgGpr(i, 2);
        const Xmm d = DefXmm(g);
        o == O(Op::VectorSetElement8) ? c.vpinsrb(d, a, x.cvt32(), lane) : c.vpinsrw(d, a, x.cvt32(), lane);
        break;
    }
    case Op::VectorGreaterS8: case Op::VectorGreaterS16: case Op::VectorGreaterS32: case Op::VectorGreaterS64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorGreaterS8: c.vpcmpgtb(d, a, b); break;
        case Op::VectorGreaterS16: c.vpcmpgtw(d, a, b); break;
        case Op::VectorGreaterS32: c.vpcmpgtd(d, a, b); break;
        default: c.vpcmpgtq(d, a, b); break;
        }
        break;
    }
    case Op::VectorGetElement32: case Op::VectorGetElement64: {
        if (skip_vec_op[Pos(g)]) {
            break;
        }
        const u8 lane = static_cast<u8>(Imm(i, 1));
        if (xmm_class[Pos(g)] && lane != 0) {  // with zeros above it
            const Xmm v = ArgXmm(i, 0);
            const Xmm d = DefXmm(g);
            o == O(Op::VectorGetElement32) ? c.vinsertps(d, v, v, static_cast<u8>(lane << 6 | 0x0E)) : c.vpsrldq(d, v, 8);
            break;
        }
        if (xmm_class[Pos(g)]) {  // lane 0, kept in XMM
            if (i.args[0].kind == 1) {
                const u32 src = Ref(i, 0);
                const Loc& sl = L(src);
                if (sl.alias && sl.xmm >= 0) {
                    int pinned_q = -1;
                    for (int qq = 0; qq < 32; ++qq) {
                        if (q_pin[qq] == sl.xmm) { pinned_q = qq; break; }
                    }
                    bool safe = pinned_q >= 0;
                    for (int j = Pos(g) + 1; safe && j <= last[Pos(g)] && j < static_cast<int>(loc.size()); ++j) {
                        const InstRec& wr = fn.insts[base + j];
                        if ((IsGuestWrite(wr) && GuestQOf(wr) == pinned_q) || def_xpin[j] == q_pin[pinned_q]) safe = false;
                    }
                    if (safe) {
                        Alias(g, sl.xmm, true);
                        break;
                    }
                }
            }
            DefXmm(g, 0);
            break;
        }
        const Xmm v = ArgXmm(i, 0);
        const Reg64 d = DefGpr(g);
        if (o == O(Op::VectorGetElement32)) {
            lane == 0 ? c.vmovd(d.cvt32(), v) : c.vpextrd(d.cvt32(), v, lane);
        } else {
            lane == 0 ? c.vmovq(d, v) : c.vpextrq(d, v, lane);
        }
        break;
    }
    case Op::VectorSetElement32: case Op::VectorSetElement64: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        if (o == O(Op::VectorSetElement32) && vec_elem_fold[Pos(g)].vec_ref != ~0u) {
            const VecElemFold& vf = vec_elem_fold[Pos(g)];
            const Xmm v = ValXmm(vf.vec_ref);
            const Xmm d = DefXmm(g);
            if (i.args[0].kind == 1 && IsZeroVec(Ref(i, 0))) {
                const u8 zmask = static_cast<u8>(0x0Fu ^ (1u << lane));
                c.vinsertps(d, v, v, static_cast<u8>((vf.src_lane << 6) | (lane << 4) | zmask));
            } else {
                const Xmm a = ArgXmm(i, 0);
                c.vinsertps(d, a, v, static_cast<u8>((vf.src_lane << 6) | (lane << 4)));
            }
            break;
        }
        const Xmm a = ArgXmm(i, 0);
        const bool vx = i.args[2].kind == 1 && (L(Ref(i, 2)).xmm >= 0 || IsZeroVec(Ref(i, 2)));
        if (vx) {
            const Xmm x = ValXmm(Ref(i, 2));
            const Xmm d = DefXmm(g);
            if (o == O(Op::VectorSetElement32)) {
                c.vinsertps(d, a, x, static_cast<u8>(lane << 4));
            } else if (lane == 0) {
                c.vmovsd(d, a, x);
            } else {
                c.vmovlhps(d, a, x);
            }
        } else {
            const Reg64 x = ArgGpr(i, 2);
            const Xmm d = DefXmm(g);
            o == O(Op::VectorSetElement32) ? c.vpinsrd(d, a, x.cvt32(), lane) : c.vpinsrq(d, a, x, lane);
        }
        break;
    }
    case Op::VectorBroadcast8: case Op::VectorBroadcast16: {
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        o == O(Op::VectorBroadcast8) ? c.vpbroadcastb(d, v) : c.vpbroadcastw(d, v);
        break;
    }
    case Op::VectorBroadcast32: case Op::VectorBroadcast64: {
        if (is_zero_vec[Pos(g)]) {
            break;  // materialized on demand via vxorps
        }
        if (IsImm(i, 0)) {
            const bool words = o == O(Op::VectorBroadcast32);
            const Address value = ptr[rip + float_constants[words ? Imm(i, 0) & 0xFFFFFFFF : Imm(i, 0)]];
            words ? c.vbroadcastss(DefXmm(g), value) : c.vmovddup(DefXmm(g), value);
            break;
        }
        const bool vx = i.args[0].kind == 1 && (L(Ref(i, 0)).xmm >= 0 || IsZeroVec(Ref(i, 0)));
        Xmm s = xmm0;
        if (vx) {
            s = ValXmm(Ref(i, 0));
        } else {
            const Reg64 x = ArgGpr(i, 0);
            s = ScratchXmm();
            c.vmovq(s, x);
        }
        const Xmm d = DefXmm(g);
        o == O(Op::VectorBroadcast32) ? c.vpshufd(d, s, 0) : c.vpshufd(d, s, 0x44);
        break;
    }
    case Op::VectorBroadcastElement8: case Op::VectorBroadcastElement16: {
        const bool bytes = o == O(Op::VectorBroadcastElement8);
        const u8 offset = static_cast<u8>(Imm(i, 1) * (bytes ? 1 : 2));
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (offset) c.vpsrldq(d, v, offset);
        bytes ? c.vpbroadcastb(d, offset ? d : v) : c.vpbroadcastw(d, offset ? d : v);
        break;
    }
    case Op::VectorBroadcastElement32: case Op::VectorBroadcastElement64: {
        if (skip_vec_op[Pos(g)]) {
            break;
        }
        const Xmm v = ArgXmm(i, 0);
        EmitLanes(i, DefXmm(g), v, v);
        break;
    }
    case Op::VectorBroadcastLower8: case Op::VectorBroadcastLower16: case Op::VectorBroadcastLower32: {
        const bool vx = i.args[0].kind == 1 && (L(Ref(i, 0)).xmm >= 0 || IsZeroVec(Ref(i, 0)));
        Xmm s = xmm0;
        if (vx) {
            s = ValXmm(Ref(i, 0));
        } else {
            const Reg64 x = ArgGpr(i, 0);
            s = ScratchXmm();
            c.vmovd(s, x.cvt32());
        }
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorBroadcastLower8)) {
            c.vpbroadcastb(d, s);
        } else if (o == O(Op::VectorBroadcastLower16)) {
            c.vpbroadcastw(d, s);
        } else {
            c.vpshufd(d, s, 0);
        }
        c.vmovq(d, d);
        break;
    }
    case Op::VectorBroadcastElementLower8: case Op::VectorBroadcastElementLower16: case Op::VectorBroadcastElementLower32: {
        const u8 lane = static_cast<u8>(Imm(i, 1));
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorBroadcastElementLower32)) {
            c.vpshufd(d, v, static_cast<u8>(lane * 0x55));
        } else {
            const bool bytes = o == O(Op::VectorBroadcastElementLower8);
            const u8 offset = static_cast<u8>(lane * (bytes ? 1 : 2));
            if (offset) c.vpsrldq(d, v, offset);
            bytes ? c.vpbroadcastb(d, offset ? d : v) : c.vpbroadcastw(d, offset ? d : v);
        }
        c.vmovq(d, d);
        break;
    }
    case Op::VectorInterleaveLower8: case Op::VectorInterleaveLower16: case Op::VectorInterleaveLower32: case Op::VectorInterleaveLower64:
    case Op::VectorInterleaveUpper8: case Op::VectorInterleaveUpper16: case Op::VectorInterleaveUpper32: case Op::VectorInterleaveUpper64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorInterleaveLower8: c.vpunpcklbw(d, a, b); break;
        case Op::VectorInterleaveLower16: c.vpunpcklwd(d, a, b); break;
        case Op::VectorInterleaveUpper8: c.vpunpckhbw(d, a, b); break;
        case Op::VectorInterleaveUpper16: c.vpunpckhwd(d, a, b); break;
        default: EmitLanes(i, d, a, b); break;
        }
        break;
    }
    case Op::VectorExtract: case Op::VectorExtractLower: {
        const u8 pos = static_cast<u8>(Imm(i, 2) / 8);  // the IR position is in bits
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorExtract)) {
            c.vpalignr(d, b, a, pos);
        } else {
            const Xmm t = ScratchXmm();
            c.vpunpcklqdq(t, a, b);
            c.vpsrldq(d, t, pos);
            c.vmovq(d, d);
        }
        break;
    }
    case Op::VectorNot: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpcmpeqd(t, t, t);
        c.vpxor(d, a, t);
        break;
    }
    case Op::VectorRotateWholeVectorRight: {
        const u8 shift = static_cast<u8>(Imm(i, 1) / 8);  // the IR amount is in bits
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vpalignr(d, a, a, shift);
        break;
    }
    case Op::VectorReverseElementsInLongGroups32: {
        const Xmm a = ArgXmm(i, 0);
        EmitLanes(i, DefXmm(g), a, a);
        break;
    }
    case Op::VectorDeinterleaveEven32: case Op::VectorDeinterleaveOdd32: case Op::VectorTranspose32: case Op::VectorTranspose64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        EmitLanes(i, DefXmm(g), a, b);
        break;
    }
    case Op::VectorMinS8: case Op::VectorMaxS8: case Op::VectorMinU8: case Op::VectorMaxU8:
    case Op::VectorMinS16: case Op::VectorMaxS16: case Op::VectorMinU16: case Op::VectorMaxU16:
    case Op::VectorMinS32: case Op::VectorMaxS32: case Op::VectorMinU32: case Op::VectorMaxU32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorMinS8: c.vpminsb(d, a, b); break;
        case Op::VectorMaxS8: c.vpmaxsb(d, a, b); break;
        case Op::VectorMinU8: c.vpminub(d, a, b); break;
        case Op::VectorMaxU8: c.vpmaxub(d, a, b); break;
        case Op::VectorMinS16: c.vpminsw(d, a, b); break;
        case Op::VectorMaxS16: c.vpmaxsw(d, a, b); break;
        case Op::VectorMinU16: c.vpminuw(d, a, b); break;
        case Op::VectorMaxU16: c.vpmaxuw(d, a, b); break;
        case Op::VectorMinS32: c.vpminsd(d, a, b); break;
        case Op::VectorMaxS32: c.vpmaxsd(d, a, b); break;
        case Op::VectorMinU32: c.vpminud(d, a, b); break;
        default: c.vpmaxud(d, a, b); break;
        }
        break;
    }
    case Op::FPVectorEqual32: case Op::FPVectorEqual64:
    case Op::FPVectorGreater32: case Op::FPVectorGreater64:
    case Op::FPVectorGreaterEqual32: case Op::FPVectorGreaterEqual64: {
        const bool is_64 = o == O(Op::FPVectorEqual64) || o == O(Op::FPVectorGreater64) || o == O(Op::FPVectorGreaterEqual64);
        const u8 quiet = quiet_compare[Pos(g)] ? 0x10 : 0;
        const u8 pred = (o == O(Op::FPVectorEqual32) || o == O(Op::FPVectorEqual64)) ? 0x00
                      : (o == O(Op::FPVectorGreater32) || o == O(Op::FPVectorGreater64)) ? 0x0E | quiet : 0x0D | quiet;
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        is_64 ? c.vcmppd(d, a, b, pred) : c.vcmpps(d, a, b, pred);
        break;
    }
    case Op::FPVectorPairedAdd32: case Op::FPVectorPairedAdd64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm ev = ScratchXmm();
        const Xmm od = ScratchXmm();
        const Xmm d = DefXmm(g);
        const bool wide = o == O(Op::FPVectorPairedAdd64);
        const auto emit = [this, wide, d, ev, od, a, b] {
            if (wide) {
                c.vunpcklpd(ev, a, b);
                c.vunpckhpd(od, a, b);
                c.vaddpd(d, ev, od);
            } else {
                c.vshufps(ev, a, b, 0x88);
                c.vshufps(od, a, b, 0xDD);
                c.vaddps(d, ev, od);
            }
        };
        emit();
        if (!opts.fast_nan) NanFixVectorRegs(g, d, wide, {ev.getIdx(), od.getIdx()}, emit);
        break;
    }
    case Op::FPVectorPairedAddLower32: {
        // result = {a0 + a1, b0 + b1, 0, 0}
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm ev = ScratchXmm();
        const Xmm od = ScratchXmm();
        const Xmm d = DefXmm(g);
        const auto emit = [this, d, ev, od, a, b] {
            c.vunpcklpd(ev, a, b);           // a0 a1 b0 b1
            c.vshufps(od, ev, ev, 0xDD);     // a1 b1 a1 b1
            c.vshufps(ev, ev, ev, 0x88);     // a0 b0 a0 b0
            c.vaddps(d, ev, od);
        };
        emit();
        if (!opts.fast_nan) {
            NanFixVectorRegs(g, d, false, {ev.getIdx(), od.getIdx()}, emit);
        }
        c.vmovq(d, d);
        break;
    }
    case Op::FPVectorDiv32: case Op::FPVectorDiv64: {
        const bool wide = o == O(Op::FPVectorDiv64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        const auto emit = [this, wide, d, a, b] { wide ? c.vdivpd(d, a, b) : c.vdivps(d, a, b); };
        emit();
        if (!opts.fast_nan) {
            NanFixVectorRegs(g, d, wide, {a.getIdx(), b.getIdx()}, emit);
        }
        break;
    }
    case Op::FPVectorSqrt32: case Op::FPVectorSqrt64: {
        const bool wide = o == O(Op::FPVectorSqrt64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        const auto emit = [this, wide, d, a] { wide ? c.vsqrtpd(d, a) : c.vsqrtps(d, a); };
        emit();
        if (!opts.fast_nan) {
            NanFixVectorRegs(g, d, wide, {a.getIdx()}, emit);
        }
        break;
    }
    case Op::FPVectorRSqrtEstimate32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        const Xmm v = ScratchXmm();
        needs_rsqrt_vec32 = true;
        Label cold, back;
        // Positive normal check on all 4 lanes: 0x00800000 <= signed(a[k]) <= 0x7F7FFFFF
        c.vmovdqu(d, ptr[rip + const_est_min32]);
        c.vpcmpgtd(d, d, a);
        c.vpcmpgtd(v, a, ptr[rip + const_est_max32]);
        c.vpor(d, d, v);
        c.vptest(d, d);
        c.jnz(cold, CodeGenerator::T_NEAR);
        // Exact ARMv8 FRSQRTE inline on all 4 lanes
        c.vpand(v, a, ptr[rip + const_est_mask32]);
        c.vpor(v, v, ptr[rip + const_est_bit15]);
        c.vsqrtps(v, v);
        c.vmovups(d, ptr[rip + const_est_one32]);
        c.vdivps(d, d, v);
        c.vpaddd(d, d, ptr[rip + const_est_half32]);
        c.vpand(d, d, ptr[rip + const_est_mask32]);
        c.L(back);
        FpCold(cold, back, {a.getIdx()}, d.getIdx(), 0, FpHelper::Info(FpHelper::kRSqrtEst, 32, false));
        break;
    }
    case Op::FPVectorToSignedFixed32: case Op::FPVectorToUnsignedFixed32: {
        // Inline cvttps2dq; lanes it cannot convert exactly (NaN, out of range, negative for
        // unsigned, exactly INT32_MIN) send the whole vector to the helper
        const bool is_u = o == O(Op::FPVectorToUnsignedFixed32);
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const u32 rounding = static_cast<u32>(Imm(i, 2));
        const Xmm x0 = ArgXmm(i, 0);
        const Xmm x = ScratchXmm();
        const Xmm d = DefXmm(g);
        Label cold, back;
        if (rounding > 3) {
            c.jmp(cold, CodeGenerator::T_NEAR);
        } else {
            c.vmovaps(x, x0);
            if (fbits != 0) {
                const float sc = std::ldexp(1.0f, static_cast<int>(fbits));
                u32 bits;
                std::memcpy(&bits, &sc, 4);
                const Reg64 t = ScratchGpr();
                const Xmm k = ScratchXmm();
                c.mov(t.cvt32(), bits);
                c.vmovd(k, t.cvt32());
                c.vpshufd(k, k, 0);
                c.vmulps(x, x, k);
            }
            if (rounding != 3) {
                static const u8 mode[3] = {0, 2, 1};
                c.vroundps(x, x, mode[rounding]);
            }
            c.vcvttps2dq(d, x);
            if (is_u) {
                const Reg64 t = ScratchGpr();
                c.vmovmskps(t.cvt32(), d);  // a sign bit: negative, NaN or >= 2^31
                c.test(t.cvt32(), t.cvt32());
                c.jnz(cold, CodeGenerator::T_NEAR);
            } else {
                const Xmm k = ScratchXmm();
                c.vpcmpeqd(k, k, k);
                c.vpslld(k, k, 31);  // 0x80000000 per lane
                c.vpcmpeqd(k, k, d);
                c.vptest(k, k);
                c.jnz(cold, CodeGenerator::T_NEAR);
            }
        }
        c.L(back);
        FpCold(cold, back, {x0.getIdx()}, d.getIdx(), 0,
               FpHelper::Info(FpHelper::kToFixed, 32, false) | (u64{fbits} << FpHelper::kFbitsShift) |
                   (u64{rounding} << FpHelper::kRoundShift) | (is_u ? FpHelper::kUnsigned : 0));
        break;
    }
    case Op::VectorReduceAdd32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vphaddd(d, a, a);
        c.vphaddd(d, d, d);
        c.vinsertps(d, d, d, 0x0E);  // zero lanes 1..3 (U128 result)
        break;
    }
    case Op::VectorSignExtend8: case Op::VectorSignExtend16: case Op::VectorSignExtend32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorSignExtend8)) c.vpmovsxbw(d, a);
        else if (o == O(Op::VectorSignExtend16)) c.vpmovsxwd(d, a);
        else c.vpmovsxdq(d, a);
        break;
    }
    case Op::VectorCountLeadingZeros32: {
        static const Xbyak::util::Cpu cpu;
        if (!cpu.has(Xbyak::util::Cpu::tLZCNT)) return Fail("LZCNT unavailable");
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        const Reg32 tmp = ScratchGpr().cvt32();
        for (u8 lane = 0; lane < 4; ++lane) {
            c.vpextrd(tmp, a, lane);
            c.lzcnt(tmp, tmp);
            if (!lane) c.vmovd(d, tmp);
            else c.vpinsrd(d, d, tmp, lane);
        }
        break;
    }
    case Op::VectorDeinterleaveEvenLower16: case Op::VectorDeinterleaveOddLower16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        c.vpunpcklqdq(d, a, b);
        if (o == O(Op::VectorDeinterleaveEvenLower16)) c.vpslld(d, d, 16);
        c.vpsrad(d, d, 16);
        c.vpackssdw(d, d, d);
        c.vmovq(d, d);
        break;
    }
    case Op::VectorPairedAddLower8: case Op::VectorPairedAddLower16: case Op::VectorPairedAddLower32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        c.vpunpcklqdq(d, a, b);
        if (o == O(Op::VectorPairedAddLower8)) {
            const Xmm temp = ScratchXmm();
            c.vpsllw(temp, d, 8);
            c.vpaddw(d, d, temp);
            c.vpsrlw(d, d, 8);
            c.vpxor(temp, temp, temp);
            c.vpackuswb(d, d, temp);
        } else {
            if (o == O(Op::VectorPairedAddLower16)) c.vphaddw(d, d, d);
            else c.vphaddd(d, d, d);
            c.vmovq(d, d);
        }
        break;
    }
    case Op::VectorZeroExtend8: case Op::VectorZeroExtend16: case Op::VectorZeroExtend32: case Op::VectorZeroExtend64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::VectorZeroExtend8)) {
            c.vpmovzxbw(d, a);
        } else if (o == O(Op::VectorZeroExtend16)) {
            c.vpmovzxwd(d, a);
        } else if (o == O(Op::VectorZeroExtend32)) {
            c.vpmovzxdq(d, a);
        } else {
            c.vmovq(d, a);
        }
        break;
    }
    case Op::FPVectorFromSignedFixed32: case Op::FPVectorFromUnsignedFixed32: {
        const u32 fbits = static_cast<u32>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (o == O(Op::FPVectorFromSignedFixed32)) {
            c.vcvtdq2ps(d, a);
        } else {
            // Split u32 into lo 16 bits + hi 16 bits -> exact float conversion
            const Xmm lo = ScratchXmm();
            const Xmm hi = ScratchXmm();
            const Xmm scale = ScratchXmm();
            const Reg64 t = ScratchGpr();
            c.vpslld(lo, a, 16);
            c.vpsrld(lo, lo, 16);
            c.vpsrld(hi, a, 16);
            c.vcvtdq2ps(lo, lo);
            c.vcvtdq2ps(hi, hi);
            c.mov(t.cvt32(), 0x47800000u);  // 65536.0f
            c.vmovd(scale, t.cvt32());
            c.vpshufd(scale, scale, 0);
            c.vfmadd231ps(lo, hi, scale);
            c.vmovaps(d, lo);
        }
        if (fbits != 0) {
            const float s = std::ldexp(1.0f, -static_cast<int>(fbits));
            u32 bits;
            std::memcpy(&bits, &s, 4);
            const Reg64 t = ScratchGpr();
            const Xmm k = ScratchXmm();
            c.mov(t.cvt32(), bits);
            c.vmovd(k, t.cvt32());
            c.vpshufd(k, k, 0);
            c.vmulps(d, d, k);
        }
        break;
    }
    case Op::FPVectorRecipStepFused32: case Op::FPVectorRecipStepFused64:
    case Op::FPRecipStepFused32: case Op::FPRecipStepFused64: {
        const bool vec = o == O(Op::FPVectorRecipStepFused32) || o == O(Op::FPVectorRecipStepFused64);
        const bool wide = o == O(Op::FPRecipStepFused64) || o == O(Op::FPVectorRecipStepFused64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        const Reg64 t = ScratchGpr();
        c.mov(t, wide ? 0x4000000000000000ull : 0x40000000ull);
        c.vmovq(d, t);
        Label cold, back;
        if (vec) {
            c.vpshufd(d, d, wide ? 0x44 : 0);
            wide ? c.vfnmadd231pd(d, a, b) : c.vfnmadd231ps(d, a, b);
            const Xmm test = ScratchXmm();
            wide ? c.vcmpunordpd(test, d, d) : c.vcmpunordps(test, d, d);
            c.vptest(test, test);
            c.jnz(cold, CodeGenerator::T_NEAR);
        } else {
            wide ? c.vfnmadd231sd(d, a, b) : c.vfnmadd231ss(d, a, b);
            wide ? c.vucomisd(d, d) : c.vucomiss(d, d);
            c.jp(cold, CodeGenerator::T_NEAR);
        }
        c.L(back);
        FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), vec ? 0 : wide ? 2 : 1,
               FpHelper::Info(FpHelper::kRecipStep, wide ? 64 : 32, !vec));
        if (!vec && !xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            wide ? c.vmovq(r, d) : c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::FPVectorRSqrtStepFused32: case Op::FPRSqrtStepFused32: {
        // (3.0f - a * b) * 0.5f
        const bool is_vec = o == O(Op::FPVectorRSqrtStepFused32);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm half = ScratchXmm();
        const Reg64 t = ScratchGpr();
        const Xmm d = DefXmm(g);
        c.mov(t.cvt32(), 0x40400000u);  // 3.0f
        c.vmovd(d, t.cvt32());
        if (is_vec) c.vpshufd(d, d, 0);
        is_vec ? c.vfnmadd231ps(d, a, b) : c.vfnmadd231ss(d, a, b);
        c.mov(t.cvt32(), 0x3F000000u);  // 0.5f
        c.vmovd(half, t.cvt32());
        if (is_vec) c.vpshufd(half, half, 0);
        is_vec ? c.vmulps(d, d, half) : c.vmulss(d, d, half);
        {
            Label cold, back;
            // d - d is NaN iff d is NaN or +/-Inf. Catching +/-Inf ensures inputs where
            // a*b overflows float (e.g. FLT_MAX < |a*b| <= 2*FLT_MAX) fall back to the
            // exact fused helper instead of returning +/-Inf when (3.0 - a*b)/2 is finite.
            if (is_vec) {
                c.vsubps(half, d, d);
                c.vcmpunordps(half, half, half);
                c.vptest(half, half);
                c.jnz(cold, CodeGenerator::T_NEAR);
            } else {
                c.vsubss(half, d, d);
                c.vucomiss(half, half);
                c.jp(cold, CodeGenerator::T_NEAR);
            }
            c.L(back);
            FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), is_vec ? 0 : 1, FpHelper::Info(FpHelper::kRSqrtStep, 32, !is_vec));
        }
        if (!is_vec && !xmm_class[Pos(g)]) {
            const Reg64 r = R(AllocGpr(static_cast<int>(g)));
            c.vmovd(r.cvt32(), d);
            xmm_owner[d.getIdx()] = kFree;
            L(g).xmm = -1;
            L(g).gpr = static_cast<s8>(r.getIdx());
        }
        break;
    }
    case Op::VectorTable:
        break;
    case Op::VectorTableLookup128: {
        const InstRec& table = I(Ref(i, 1));
        const Xmm indices = ArgXmm(i, 2);
        const Xmm d = DefXmm(g);
        const Xmm bias = ScratchXmm();
        const Xmm idx = ScratchXmm();
        const Reg32 t = ScratchGpr().cvt32();
        auto splat = [&](Xmm x, int v) {
            c.mov(t, v);
            c.vmovd(x, t);
            c.vpbroadcastb(x, x);
        };
        // Unsigned saturating +112 leaves the low nibble unchanged and sets
        // PSHUFB's zero bit for every index outside [0,16), including 128..255.
        splat(bias, 0x70);
        int n = 0;
        for (; n < 4 && table.args[n].kind; ++n) {
            const Xmm source = ArgXmm(table, n);
            if (n) {
                splat(idx, n * 16);
                c.vpsubb(idx, indices, idx);
            }
            c.vpaddusb(idx, n ? idx : indices, bias);
            c.vpshufb(n ? idx : d, source, idx);
            if (n) c.vpor(d, d, idx);
            // A four register table must not hold every source at once: the next load may spill it
            const int si = source.getIdx();
            if (si != indices.getIdx() && si != d.getIdx()) {
                if (xmm_owner[si] == kScratchOwner) xmm_owner[si] = kFree;
                locked_xmm &= ~(1u << si);
            }
        }
        if (!n) return Fail("empty vector table");
        if (i.args[0].kind != 1 || !IsZeroVec(Ref(i, 0))) {
            splat(bias, 128 - n * 16);
            c.vpaddusb(idx, indices, bias);
            c.vpblendvb(d, d, ArgXmm(i, 0), idx);
        }
        for (const ArgRec& a : table.args) {
            if (a.kind == 1 && last[a.ref - base] == Pos(g) && L(a.ref).defined) FreeValue(a.ref);
        }
        break;
    }
    case Op::VectorSignedSaturatedNarrowToUnsigned16: case Op::VectorSignedSaturatedNarrowToUnsigned32:
    case Op::VectorSignedSaturatedNarrowToSigned16: case Op::VectorSignedSaturatedNarrowToSigned32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm tmp = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpxor(tmp, tmp, tmp);
        // Widen the packed lanes again. Any difference sets the sticky FPSR.QC flag.
        switch (static_cast<Op>(o)) {
        case Op::VectorSignedSaturatedNarrowToUnsigned16: c.vpackuswb(d, a, tmp); c.vpmovzxbw(tmp, d); break;
        case Op::VectorSignedSaturatedNarrowToUnsigned32: c.vpackusdw(d, a, tmp); c.vpmovzxwd(tmp, d); break;
        case Op::VectorSignedSaturatedNarrowToSigned16: c.vpacksswb(d, a, tmp); c.vpmovsxbw(tmp, d); break;
        default: c.vpackssdw(d, a, tmp); c.vpmovsxwd(tmp, d); break;
        }
        c.vpxor(tmp, tmp, a);
        c.vptest(tmp, tmp);
        SetQcIfNonZero();
        break;
    }
    case Op::VectorNarrow16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpsllw(t, a, 8);
        c.vpsrlw(t, t, 8);
        c.vpackuswb(d, t, t);
        c.vmovq(d, d);
        break;
    }
    case Op::VectorNarrow64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vpshufd(d, a, 0x08);
        c.vmovq(d, d);
        break;
    }
    case Op::VectorNarrow32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const Xmm d = DefXmm(g);
        c.vpslld(t, a, 16);
        c.vpsrad(t, t, 16);
        c.vpackssdw(d, t, t);
        c.vmovq(d, d);
        break;
    }
    case Op::FPVectorRecipEstimate32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        const Xmm v = ScratchXmm();
        needs_recip_vec32 = true;
        Label cold, back;
        // Normal input & normal result check on all 4 lanes: 0x00800000 <= (a[k] & 0x7F800000) <= 0x7E000000
        c.vpand(v, a, ptr[rip + const_est_exp32]);
        c.vmovdqu(d, ptr[rip + const_est_min32]);
        c.vpcmpgtd(d, d, v);
        c.vpcmpgtd(v, v, ptr[rip + const_est_rmax32]);
        c.vpor(d, d, v);
        c.vptest(d, d);
        c.jnz(cold, CodeGenerator::T_NEAR);
        // Exact ARMv8 FRECPE inline on all 4 lanes
        c.vpand(v, a, ptr[rip + const_est_mask32]);
        c.vpor(v, v, ptr[rip + const_est_half32]);
        c.vmovups(d, ptr[rip + const_est_one32]);
        c.vdivps(d, d, v);
        c.vpaddd(d, d, ptr[rip + const_est_half32]);
        c.vpand(d, d, ptr[rip + const_est_mask32]);
        c.L(back);
        FpCold(cold, back, {a.getIdx()}, d.getIdx(), 0, FpHelper::Info(FpHelper::kRecipEst, 32, false));
        break;
    }
    case Op::VectorEqual8: case Op::VectorEqual16: case Op::VectorEqual32: case Op::VectorEqual64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorEqual8: c.vpcmpeqb(d, a, b); break;
        case Op::VectorEqual16: c.vpcmpeqw(d, a, b); break;
        case Op::VectorEqual32: c.vpcmpeqd(d, a, b); break;
        default: c.vpcmpeqq(d, a, b); break;
        }
        break;
    }
    case Op::FPVectorAbs32: case Op::FPVectorAbs64: case Op::FPVectorNeg32: case Op::FPVectorNeg64: {
        const bool is_neg = o == O(Op::FPVectorNeg32) || o == O(Op::FPVectorNeg64);
        const bool is_64 = o == O(Op::FPVectorNeg64) || o == O(Op::FPVectorAbs64);
        const Xmm a = ArgXmm(i, 0);
        const u64 sign = is_64 ? 0x8000000000000000ull : 0x8000000080000000ull;
        const Address k = ptr[rip + vector_constants[is_neg ? sign : ~sign]];
        const Xmm d = DefXmm(g);
        if (is_neg) {
            is_64 ? c.vxorpd(d, a, k) : c.vxorps(d, a, k);
        } else {
            is_64 ? c.vandpd(d, a, k) : c.vandps(d, a, k);
        }
        break;
    }
    case Op::FPVectorMin32: case Op::FPVectorMin64: case Op::FPVectorMax32: case Op::FPVectorMax64:
    case Op::FPVectorMinNumeric32: case Op::FPVectorMinNumeric64: case Op::FPVectorMaxNumeric32: case Op::FPVectorMaxNumeric64: {
        const bool is_64 = o == O(Op::FPVectorMin64) || o == O(Op::FPVectorMax64) ||
                           o == O(Op::FPVectorMinNumeric64) || o == O(Op::FPVectorMaxNumeric64);
        const bool is_max = o == O(Op::FPVectorMax32) || o == O(Op::FPVectorMax64) ||
                            o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64);
        const bool numeric = o == O(Op::FPVectorMinNumeric32) || o == O(Op::FPVectorMinNumeric64) ||
                             o == O(Op::FPVectorMaxNumeric32) || o == O(Op::FPVectorMaxNumeric64);
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm eq = ScratchXmm();
        const Xmm z = ScratchXmm();  // before the first jump to cold: an allocation may spill
        const Xmm d = DefXmm(g);
        Label cold, back;
        is_64 ? c.vcmpunordpd(eq, a, b) : c.vcmpunordps(eq, a, b);
        c.vptest(eq, eq);
        c.jnz(cold, CodeGenerator::T_NEAR);  // a NaN lane: helper for every lane
        if (is_max) {
            is_64 ? c.vmaxpd(d, a, b) : c.vmaxps(d, a, b);
        } else {
            is_64 ? c.vminpd(d, a, b) : c.vminps(d, a, b);
        }
        is_64 ? c.vcmpeqpd(eq, a, b) : c.vcmpeqps(eq, a, b);
        is_max ? c.vandps(z, a, b) : c.vorps(z, a, b);
        c.vblendvps(d, d, z, eq);
        const Address one = ptr[rip + vector_constants[is_64 ? 0x3FF0000000000000ull : 0x3F8000003F800000ull]];
        if (is_64) {
            c.vmulpd(d, d, one);
        } else {
            c.vmulps(d, d, one);
        }
        c.L(back);
        FpCold(cold, back, {a.getIdx(), b.getIdx()}, d.getIdx(), 0,
               FpHelper::Info(static_cast<FpHelper::Op>(is_max ? (numeric ? FpHelper::kMaxNum : FpHelper::kMax)
                                                               : (numeric ? FpHelper::kMinNum : FpHelper::kMin)),
                              is_64 ? 64 : 32, false));
        break;
    }
    case Op::VectorZeroUpper: {
        if (skip_vec_op[Pos(g)]) {
            break;
        }
        if (skip_xmm_zext[Pos(g)]) {
            if (i.args[0].kind == 1) {
                const u32 r0 = Ref(i, 0);
                if (r0 >= base && r0 < base + loc.size() && L(r0).xmm >= 0 &&
                    xmm_owner[L(r0).xmm] == kPinned && last[r0 - base] > Pos(g) &&
                    last[Pos(g)] <= last[r0 - base]) {
                    Alias(g, L(r0).xmm, true, L(r0).xmm_lane);
                    break;
                }
            }
            DefXmm(g, 0);
            break;
        }
        const Xmm v = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        c.vmovq(d, v);
        break;
    }
    case Op::AESEncryptSingleRound: case Op::AESDecryptSingleRound:
    case Op::AESMixColumns: case Op::AESInverseMixColumns: {
        static const Xbyak::util::Cpu cpu;
        if (!cpu.has(Xbyak::util::Cpu::tAESNI)) return Fail("AES-NI unavailable");
        const Xmm d = DefXmm(g, 0);
        if (o == O(Op::AESInverseMixColumns)) {
            c.aesimc(d, d);
        } else {
            const Xmm zero = ScratchXmm();
            c.vpxor(zero, zero, zero);
            if (o == O(Op::AESEncryptSingleRound)) c.aesenclast(d, zero);
            else {
                c.aesdeclast(d, zero);
                // Cancel InvShiftRows/InvSubBytes, leaving just MixColumns.
                if (o == O(Op::AESMixColumns)) c.aesenc(d, zero);
            }
        }
        break;
    }
    case Op::SHA256Hash: case Op::SHA256MessageSchedule0: case Op::SHA256MessageSchedule1: {
        static const Xbyak::util::Cpu cpu;
        if (!cpu.has(Xbyak::util::Cpu::tSHA)) return Fail("SHA extensions unavailable");
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        if (o == O(Op::SHA256MessageSchedule0)) {
            const Xmm d = DefXmm(g, 0);
            c.sha256msg1(d, b);
            break;
        }
        const Xmm words = ArgXmm(i, 2);
        if (o == O(Op::SHA256MessageSchedule1)) {
            const Xmm d = DefXmm(g);
            c.vpalignr(d, words, b, 4);
            c.vpaddd(d, a, d);
            c.sha256msg2(d, words);
            break;
        }
        // SHA256RNDS2 consumes XMM0 implicitly. Reserve it for both
        // rounds, preserving a live value even if it is one of the inputs.
        const bool save = xmm_owner[0] != kFree;
        if (!save) xmm_owner[0] = kScratchOwner;
        locked_xmm |= 1;
        used_host_xmm_mask |= 1;
        const Xmm saved = ScratchXmm();
        const Xmm x = ScratchXmm();
        const Xmm d = DefXmm(g);
        if (save) c.vmovaps(saved, xmm0);
        c.vshufps(x, b, a, 0xBB);
        c.vshufps(d, b, a, 0x11);
        c.vmovaps(xmm0, words);
        c.sha256rnds2(x, d);
        c.vpunpckhqdq(xmm0, xmm0, xmm0);
        c.sha256rnds2(d, x);
        c.vshufps(d, d, x, Imm(i, 3) ? 0xBB : 0x11);
        if (save) c.vmovaps(xmm0, saved);
        break;
    }
    case Op::VectorReverseBits: {
        static const bool has_gfni = [] {
            Xbyak::util::Cpu cpu;
            return cpu.has(Xbyak::util::Cpu::tGFNI);
        }();
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        if (has_gfni) {
            const Reg64 bits = ScratchGpr();
            const Xmm mat = ScratchXmm();
            c.mov(bits, 0x8040201008040201ull);
            c.vmovq(mat, bits);
            c.vpbroadcastq(mat, mat);
            c.vgf2p8affineqb(d, a, mat, 0);
        } else {
            const Reg64 bits = ScratchGpr();
            const Xmm lut_lo = ScratchXmm();
            const Xmm lut_hi = ScratchXmm();
            const Xmm mask = ScratchXmm();
            const Xmm hi = ScratchXmm();
            c.mov(bits, 0x0E060A020C040800ull);
            c.vmovq(lut_lo, bits);
            c.mov(bits, 0x0F070B030D050901ull);
            c.vpinsrq(lut_lo, lut_lo, bits, 1);
            c.vpsllw(lut_hi, lut_lo, 4);
            c.mov(bits.cvt32(), 0x0F0F0F0Fu);
            c.vmovd(mask, bits.cvt32());
            c.vpbroadcastd(mask, mask);
            c.vpand(hi, a, mask);
            c.vpshufb(lut_hi, lut_hi, hi);
            c.vpsrld(hi, a, 4);
            c.vpand(hi, hi, mask);
            c.vpshufb(d, lut_lo, hi);
            c.vpor(d, d, lut_hi);
        }
        break;
    }
    case Op::VectorPopulationCount: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm table = ScratchXmm();
        const Xmm mask = ScratchXmm();
        const Xmm hi = ScratchXmm();
        const Xmm d = DefXmm(g);
        const Reg64 bits = ScratchGpr();
        c.mov(bits, 0x0302020102010100ull);
        c.vmovq(table, bits);
        c.mov(bits, 0x0403030203020201ull);
        c.vpinsrq(table, table, bits, 1);
        c.mov(bits.cvt32(), 15);
        c.vmovd(mask, bits.cvt32());
        c.vpbroadcastb(mask, mask);
        c.vpsrlw(hi, a, 4);
        c.vpand(d, a, mask);
        c.vpand(hi, hi, mask);
        c.vpshufb(d, table, d);
        c.vpshufb(hi, table, hi);
        c.vpaddb(d, d, hi);
        break;
    }
    case Op::VectorArithmeticVShift32: case Op::VectorLogicalVShift32: {
        // USHL uses only the signed low byte in each lane. AVX2 zeroes
        // out-of-range counts, so the two directions can be combined.
        const Xmm a = ArgXmm(i, 0);
        const Xmm counts = ArgXmm(i, 1);
        const Xmm shift = ScratchXmm();
        const Xmm left = ScratchXmm();
        const Xmm right = ScratchXmm();
        c.vpslld(shift, counts, 24);
        c.vpsrad(shift, shift, 24);
        c.vpsllvd(left, a, shift);
        c.vpxor(right, right, right);
        c.vpsubd(shift, right, shift);
        if (o == O(Op::VectorArithmeticVShift32)) {
            // Arithmetic overshifts sign-fill, so mask out positive counts.
            c.vpsravd(right, a, shift);
            c.vpsrad(shift, shift, 31);
            c.vpandn(right, shift, right);
        } else c.vpsrlvd(right, a, shift);
        const Xmm d = DefXmm(g);
        c.vpor(d, left, right);
        break;
    }
    case Op::VectorMultiply16: case Op::VectorMultiply32:
    case Op::VectorAnd: case Op::VectorOr: case Op::VectorEor: case Op::VectorAdd8: case Op::VectorAdd16: case Op::VectorAdd32:
    case Op::VectorAdd64: case Op::VectorSub8: case Op::VectorSub16: case Op::VectorSub32: case Op::VectorSub64: {
        if (is_zero_vec[Pos(g)]) {
            break;
        }
        if ((o == O(Op::VectorOr) || o == O(Op::VectorAnd)) && i.args[0].kind == 1 && i.args[1].kind == 1 &&
            i.args[0].ref == i.args[1].ref) {
            DefXmm(g, 0);
            break;
        }
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorAnd: c.vpand(d, a, b); break;
        case Op::VectorOr: c.vpor(d, a, b); break;
        case Op::VectorEor: c.vpxor(d, a, b); break;
        case Op::VectorAdd8: c.vpaddb(d, a, b); break;
        case Op::VectorAdd16: c.vpaddw(d, a, b); break;
        case Op::VectorAdd32: c.vpaddd(d, a, b); break;
        case Op::VectorMultiply16: c.vpmullw(d, a, b); break;
        case Op::VectorMultiply32: c.vpmulld(d, a, b); break;
        case Op::VectorAdd64: c.vpaddq(d, a, b); break;
        case Op::VectorSub8: c.vpsubb(d, a, b); break;
        case Op::VectorSub16: c.vpsubw(d, a, b); break;
        case Op::VectorSub32: c.vpsubd(d, a, b); break;
        default: c.vpsubq(d, a, b); break;
        }
        break;
    }
    case Op::VectorAndNot: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);  // ~b & a
        c.vpandn(d, b, a);
        break;
    }
    case Op::VectorLogicalShiftLeft16: case Op::VectorLogicalShiftLeft32: case Op::VectorLogicalShiftLeft64:
    case Op::VectorArithmeticShiftRight16: case Op::VectorArithmeticShiftRight32:
    case Op::VectorLogicalShiftRight16: case Op::VectorLogicalShiftRight32: case Op::VectorLogicalShiftRight64: {
        const u8 s = static_cast<u8>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        switch (static_cast<Op>(o)) {
        case Op::VectorLogicalShiftLeft16: c.vpsllw(d, a, s); break;
        case Op::VectorLogicalShiftLeft32: c.vpslld(d, a, s); break;
        case Op::VectorLogicalShiftLeft64: c.vpsllq(d, a, s); break;
        case Op::VectorArithmeticShiftRight16: c.vpsraw(d, a, s); break;
        case Op::VectorArithmeticShiftRight32: c.vpsrad(d, a, s); break;
        case Op::VectorLogicalShiftRight16: c.vpsrlw(d, a, s); break;
        case Op::VectorLogicalShiftRight32: c.vpsrld(d, a, s); break;
        default: c.vpsrlq(d, a, s); break;
        }
        break;
    }
    case Op::FPVectorAdd32: case Op::FPVectorAdd64: case Op::FPVectorSub32: case Op::FPVectorSub64: case Op::FPVectorMul32:
    case Op::FPVectorMul64: case Op::FPVectorMulAdd32: case Op::FPVectorMulAdd64: {
        const bool wide = o == O(Op::FPVectorAdd64) || o == O(Op::FPVectorSub64) || o == O(Op::FPVectorMul64) || o == O(Op::FPVectorMulAdd64);
        const bool three = o == O(Op::FPVectorMulAdd32) || o == O(Op::FPVectorMulAdd64);
        const FpMemFold& mf = fp_mem_fold[Pos(g)];
        const auto can_reuse_xmm = [&](int arg) -> bool {
            if (i.args[arg].kind != 1) return false;
            const u32 v = Ref(i, arg);
            const Loc& l = L(v);
            return l.xmm >= 0 && !l.alias && last[v - base] == Pos(g) && xmm_owner[l.xmm] == static_cast<int>(v);
        };
        if (opts.fast_nan && mf.load_ref != ~0u) {
            const InstRec& li = I(mf.load_ref);
            const auto [va, disp] = MemOperand(li, 16, false);
            const Address mem = Mem(va, 128, disp);
            if (!three) {
                const int other = 1 - mf.arg_idx;
                const Xmm a = ArgXmm(i, other);
                const Xmm d = DefXmm(g);
                switch (static_cast<Op>(o)) {
                case Op::FPVectorAdd32: c.vaddps(d, a, mem); break;
                case Op::FPVectorAdd64: c.vaddpd(d, a, mem); break;
                case Op::FPVectorSub32: c.vsubps(d, a, mem); break;
                case Op::FPVectorSub64: c.vsubpd(d, a, mem); break;
                case Op::FPVectorMul32: c.vmulps(d, a, mem); break;
                default: c.vmulpd(d, a, mem); break;
                }
            } else if (mf.arg_idx == 0) {
                const int r_arg = can_reuse_xmm(1) ? 1 : (can_reuse_xmm(2) ? 2 : 1);
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm oreg = ArgXmm(i, o_arg);
                const Xmm d = DefXmm(g, r_arg);
                wide ? c.vfmadd213pd(d, oreg, mem) : c.vfmadd213ps(d, oreg, mem);
            } else {
                const int o_arg = (mf.arg_idx == 2) ? 1 : 2;
                const Xmm oreg = ArgXmm(i, o_arg);
                const Xmm d = DefXmm(g, 0);
                wide ? c.vfmadd231pd(d, oreg, mem) : c.vfmadd231ps(d, oreg, mem);
            }
            break;
        }
        if (three && (opts.fast_nan || (fma_fz0_used && nan_covered[Pos(g)]))) {
            if (can_reuse_xmm(0)) {
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                const Xmm d = DefXmm(g, 0);
                wide ? c.vfmadd231pd(d, b, cc) : c.vfmadd231ps(d, b, cc);
            } else if (can_reuse_xmm(1) || can_reuse_xmm(2)) {
                const int r_arg = can_reuse_xmm(1) ? 1 : 2;
                const int o_arg = (r_arg == 1) ? 2 : 1;
                const Xmm a = ArgXmm(i, 0);
                const Xmm oreg = ArgXmm(i, o_arg);
                const Xmm d = DefXmm(g, r_arg);
                wide ? c.vfmadd213pd(d, oreg, a) : c.vfmadd213ps(d, oreg, a);
            } else {
                const Xmm a = ArgXmm(i, 0);
                const Xmm b = ArgXmm(i, 1);
                const Xmm cc = ArgXmm(i, 2);
                const Xmm d = DefXmm(g);
                c.vmovaps(d, a);
                wide ? c.vfmadd231pd(d, b, cc) : c.vfmadd231ps(d, b, cc);
            }
            break;
        }
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm cc = three ? ArgXmm(i, 2) : b;
        const bool to_pin = direct_pin_q[Pos(g)] >= 0 && !three && opts.fast_nan;
        const Xmm d = to_pin ? X(q_pin[direct_pin_q[Pos(g)]]) : DefXmm(g);
        const auto emit = [this, o, d, a, b, cc, three] {
            if (three) {
                c.vmovaps(d, a);
            }
            switch (static_cast<Op>(o)) {
            case Op::FPVectorAdd32: c.vaddps(d, a, b); break;
            case Op::FPVectorAdd64: c.vaddpd(d, a, b); break;
            case Op::FPVectorSub32: c.vsubps(d, a, b); break;
            case Op::FPVectorSub64: c.vsubpd(d, a, b); break;
            case Op::FPVectorMul32: c.vmulps(d, a, b); break;
            case Op::FPVectorMul64: c.vmulpd(d, a, b); break;
            case Op::FPVectorMulAdd32: c.vfmadd231ps(d, b, cc); break;
            default: c.vfmadd231pd(d, b, cc); break;
            }
        };
        emit();
        if (to_pin && last[Pos(g)] > Pos(g) + 1) {
            Alias(g, q_pin[direct_pin_q[Pos(g)]], true);
        }
        if (!opts.fast_nan) {
            if (three) {
                if (fma_fz0_used) {
                    if (!nan_covered[Pos(g)]) {
                        // FPCR == 0 guaranteed by entry guard: pure NaN check, zero constant-pool loads.
                        const Xmm tmp = ScratchXmm();
                        Label cold, back;
                        wide ? c.vcmpunordpd(tmp, d, d) : c.vcmpunordps(tmp, d, d);
                        c.vptest(tmp, tmp);
                        c.jnz(cold, CodeGenerator::T_NEAR);
                        c.L(back);
                        FpCold(cold, back, {a.getIdx(), b.getIdx(), cc.getIdx()}, d.getIdx(), 0,
                               FpHelper::Info(FpHelper::kMulAdd, wide ? 64 : 32, false) | FpHelper::kHostResult,
                               PrepareNanReplay(g, emit));
                    }
                } else {
                    // Route NaN OR any lane with |lane| == smallest_normal (FPCR.FZ before-rounding flush)
                    // to exact FpHelper::kMulAdd using pure AVX (1 scratch XMM, 0 GPRs, 1 branch).
                    // Predicate 8 (EQ_UQ) yields all-ones for |d[k]| == FLT_MIN/DBL_MIN OR NaN.
                    const Xmm tmp = ScratchXmm();
                    Label cold, back;
                    if (wide) {
                        needs_fma_const64 = true;
                        c.vandpd(tmp, d, ptr[rip + const_fma_abs64]);
                        c.vcmppd(tmp, tmp, ptr[rip + const_fma_min64], 8);
                    } else {
                        needs_fma_const32 = true;
                        c.vandps(tmp, d, ptr[rip + const_fma_abs32]);
                        c.vcmpps(tmp, tmp, ptr[rip + const_fma_min32], 8);
                    }
                    c.vptest(tmp, tmp);
                    c.jnz(cold, CodeGenerator::T_NEAR);
                    c.L(back);
                    FpCold(cold, back, {a.getIdx(), b.getIdx(), cc.getIdx()}, d.getIdx(), 0,
                           FpHelper::Info(FpHelper::kMulAdd, wide ? 64 : 32, false) | FpHelper::kHostResult,
                           PrepareNanReplay(g, emit));
                }
            } else {
                NanFixVectorRegs(g, d, wide, {a.getIdx(), b.getIdx()}, emit);
            }
        }
        break;
    }
    case Op::A64GetFPSR: {
        // Same as the flush at exit: sticky MXCSR flags IE -> IOC, ZE/OE/UE/PE -> DZC/OFC/UFC/IXC
        const Reg64 d = DefGpr(g);
        const Reg64 t = ScratchGpr();
        c.vstmxcsr(dword[r15 + offsetof(AotGuestState, pad_tail)]);
        c.mov(d.cvt32(), dword[r15 + offsetof(AotGuestState, pad_tail)]);
        c.mov(t.cvt32(), d.cvt32());
        c.and_(d.cvt32(), 0x01u);
        c.and_(t.cvt32(), 0x3Cu);
        c.shr(t.cvt32(), 1);
        c.or_(d.cvt32(), t.cvt32());
        c.or_(d.cvt32(), dword[r15 + offsetof(AotGuestState, fpsr)]);
        break;
    }
    case Op::A64SetFPSR: {
        const Reg64 v = ArgGpr(i, 0);
        c.mov(dword[r15 + offsetof(AotGuestState, fpsr)], v.cvt32());
        // The sticky host flags belong to the old value
        c.vstmxcsr(dword[r15 + offsetof(AotGuestState, pad_tail)]);
        c.and_(dword[r15 + offsetof(AotGuestState, pad_tail)], ~0x3Fu);
        c.vldmxcsr(dword[r15 + offsetof(AotGuestState, pad_tail)]);
        break;
    }
    case Op::A64SetFPCR: {
        // MSR FPCR ends the block with a return to the dispatcher, which picks the code for the
        // new value; nothing after it runs with the old one.
        const Reg64 v = ArgGpr(i, 0);
        c.mov(dword[r15 + offsetof(AotGuestState, fpcr)], v.cvt32());
        break;
    }
    case Op::A64InstructionCacheOperationRaised: {
        // The host runs it when the block returns to the dispatcher, right after
        if (IsImm(i, 1)) {
            const Reg64 t = ScratchGpr();
            c.mov(t, Imm(i, 1));
            c.mov(qword[r15 + offsetof(AotGuestState, cache_op_value)], t);
        } else {
            c.mov(qword[r15 + offsetof(AotGuestState, cache_op_value)], ArgGpr(i, 1));
        }
        c.mov(dword[r15 + offsetof(AotGuestState, cache_op)], static_cast<u32>(Imm(i, 0) + 1));
        break;
    }
    case Op::A64GetCNTFRQ: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), 19200000u);  // Hardware::CNTFREQ, as configured for Dynarmic
        break;
    }
    case Op::A64GetDCZID: {
        const Reg64 d = DefGpr(g);
        c.mov(d.cvt32(), 4u);  // dczid_el0 of the translation config: 64-byte DC ZVA
        break;
    }
    case Op::Pack2x64To1x128: {
        const Reg64 lo = ArgGpr(i, 0);
        const Reg64 hi = ArgGpr(i, 1);
        const Xmm d = DefXmm(g);
        c.vmovq(d, lo);
        c.vpinsrq(d, d, hi, 1);
        break;
    }
    case Op::A64ExclusiveReadMemory128: {
        const Reg64 va = ArgGpr(i, 1);
        locked_gpr |= 1u << va.getIdx();
        const Xmm d = DefXmm(g);
        const Reg64 t = ScratchGpr();
        PublishReservation(va, t, ScratchGpr());
        const u32 trap_off = static_cast<u32>(c.getSize());
        c.vmovups(d, Mem(va, 128, 0));
        EmitFastmemLoadFallback(trap_off, va, 0, 16, true, d.getIdx());
        c.mov(qword[r15 + kStExclAddr], va);
        c.vmovq(t, d);
        c.mov(qword[r15 + kStExclValue], t);
        c.vpextrq(t, d, 1);
        c.mov(qword[r15 + offsetof(AotGuestState, excl_value_hi)], t);
        c.mov(dword[r15 + kStExclSize], 16u | kExclusivePublished);
        break;
    }
    default: {
        if (LowerVectorOp(i, g)) break;
        // Rare operations run in C++ through a cold call; a function never leaves the tier for one
        if (!FpHelper::HasIrOp(o)) {
            return Fail(std::string("unsupported opcode ") + std::to_string(o));
        }
        std::vector<IrArg> args;
        u64 info = IrOpInfo(o);
        const auto value_arg = [&](const InstRec& in, int a, int off, bool force_xmm) {
            if (in.args[a].kind != 1) {
                args.push_back({IrArg::kImm, -1, in.args[a].imm, off});
            } else if (I(Ref(in, a)).type & kU128) {
                args.push_back({IrArg::kXmm128, ArgXmm(in, a).getIdx(), 0, off});
            } else if (force_xmm || xmm_class[Ref(in, a) - base]) {
                args.push_back({IrArg::kXmm64, ArgXmm(in, a).getIdx(), 0, off});
            } else {
                args.push_back({IrArg::kGpr, ArgGpr(in, a).getIdx(), 0, off});
            }
        };
        if (o == O(Op::A64ExclusiveWriteMemory128)) {
            value_arg(i, 1, 0, false);
            value_arg(i, 2, 16, false);
        } else if (o == O(Op::VectorTableLookup64)) {
            // defaults and indices share operand 0, the table registers fill the next 32 bytes
            const InstRec& table = I(Ref(i, 1));
            int n = 0;
            for (; n < 4 && table.args[n].kind; ++n) value_arg(table, n, 16 + 8 * n, true);
            value_arg(i, 0, 0, true);
            value_arg(i, 2, 8, true);
            info |= static_cast<u64>(n) << FpHelper::kIrTableShift;
        } else {
            for (int a = 0; a < i.nargs && a < 3; ++a) value_arg(i, a, 16 * a, false);
        }
        int res_kind = -1;
        int ridx = -1;
        if (I(g).type & kU128) {
            res_kind = 0;
            ridx = DefXmm(g).getIdx();
        } else if (xmm_class[Pos(g)]) {
            res_kind = 2;
            ridx = DefXmm(g).getIdx();
        } else {
            res_kind = 3;
            ridx = DefGpr(g).getIdx();
        }
        Label cold, back;
        c.jmp(cold, CodeGenerator::T_NEAR);
        c.L(back);
        IrCold(cold, back, std::move(args), ridx, res_kind, info);
        if (o == O(Op::VectorTableLookup64)) {
            for (const ArgRec& a : I(Ref(i, 1)).args) {
                if (a.kind == 1 && last[a.ref - base] == Pos(g) && L(a.ref).defined) FreeValue(a.ref);
            }
        }
        break;
    }
    }

    // values that die here
    for (int a = 0; a < i.nargs; ++a) {
        if (i.args[a].kind == 1) {
            const u32 v = Ref(i, a);
            if (v >= base && v - base < loc.size() && last[v - base] <= Pos(g) && L(v).defined) {
                FreeValue(v);
            }
        }
    }
    if (i.nargs >= 2 && i.args[1].kind == 1) {
        const u32 v = Ref(i, 1);
        if (v >= base && v < base + addr_fold.size()) {
            const u32 br = addr_fold[v - base].base_ref;
            if (br != ~0u && last[br - base] <= Pos(g) && L(br).defined) {
                FreeValue(br);
            }
        }
    }
    if (fused[Pos(g)]) {
        const u32 opg = static_cast<u32>(fuse_src[Pos(g)]);
        const InstRec& op = I(opg);
        const auto drop = [&](u32 v) {
            if (v >= base && last[v - base] <= Pos(g) && L(v).defined) {
                FreeValue(v);
            }
        };
        if (SrcOf(op) == Src::Logic && !test_only[opg - base]) {
            drop(opg);
        } else {
            for (int a = 0; a < 2; ++a) {
                if (op.args[a].kind == 1) {
                    drop(Ref(op, a));
                }
            }
        }
    }
    if (nzcv_src[Pos(g)] >= 0) {
        const u32 v = static_cast<u32>(nzcv_src[Pos(g)]);
        if (last[v - base] <= Pos(g) && L(v).defined) FreeValue(v);
    }
    if (ldp_pair[Pos(g)].hx >= 0) {
        const u32 br = ldp_pair[Pos(g)].base_ref;
        if (br >= base && br < base + loc.size() && last[br - base] <= Pos(g) && L(br).defined) {
            FreeValue(br);
        }
    }
    if (stp_pair[Pos(g)].hx >= 0) {
        const u32 br = stp_pair[Pos(g)].base_ref;
        if (br >= base && br < base + loc.size() && last[br - base] <= Pos(g) && L(br).defined) {
            FreeValue(br);
        }
    }
    if (vec_elem_fold[Pos(g)].vec_ref != ~0u) {
        const u32 vr = vec_elem_fold[Pos(g)].vec_ref;
        if (last[vr - base] <= Pos(g) && L(vr).defined) {
            FreeValue(vr);
        }
    }
    if (L(g).defined && last[Pos(g)] <= Pos(g)) {
        FreeValue(g);
    }
    for (u32 p : pseudo_of[Pos(g)]) {
        if (last[p - base] <= Pos(g) && L(p).defined) {
            FreeValue(p);
        }
    }
    if (fp_mem_fold[Pos(g)].load_ref != ~0u) {
        const InstRec& li = I(fp_mem_fold[Pos(g)].load_ref);
        if (li.args[1].kind == 1 && li.args[1].ref >= base && li.args[1].ref < base + loc.size()) {
            const u32 aref = li.args[1].ref;
            const u32 bref = addr_fold[aref - base].base_ref != ~0u ? addr_fold[aref - base].base_ref : aref;
            if (bref >= base && bref < base + loc.size() && last[bref - base] <= Pos(g) && L(bref).defined) {
                FreeValue(bref);
            }
        }
    }
    if (page_base_reg >= 0 && Pos(g) >= page_base_last) {
        gpr_owner[page_base_reg] = kFree;
        page_base_reg = -1;
    }
    if (Pos(g) >= mask_last) DropMask();
    FreeScratch();
    return error.empty();
}

}  // namespace NxCpu::Aot::Internal::X64
#endif
