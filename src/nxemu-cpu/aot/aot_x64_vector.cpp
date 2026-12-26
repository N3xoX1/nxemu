// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Integer vector operations that take several x86 instructions, and the half precision conversions.
// The results are those of aot_op_helpers.cpp, which still runs the operations that games hardly use.
//
// The destination may be the register of an operand: it is written once, after the last read of them.
#if defined(_M_X64) || defined(__x86_64__)
#include "aot_x64_internal.h"

namespace NxCpu::Aot::Internal::X64 {

// The same 64 bits in both halves of x
void OwnCompiler::LoadBroadcast(const Xmm& x, u64 imm) {
    if (imm == 0) {
        c.vpxor(x, x, x);
    } else if (imm == ~u64{0}) {
        c.vpcmpeqd(x, x, x);
    } else {
        EmitWithConstant(imm, [this, x](const Label& at) { c.vpbroadcastq(x, qword[rip + at]); });
    }
}

// Sets the sticky FPSR.QC when the host flags say "not zero", after `fix` has corrected the result
void OwnCompiler::SetQcIfNonZero(std::function<void()> fix) {
    Label cold, back;
    c.jnz(cold, CodeGenerator::T_NEAR);
    c.L(back);
    deferred.push_back([this, cold, back, fix = std::move(fix)]() mutable {
        c.L(cold);
        if (fix) fix();
        c.or_(dword[r15 + offsetof(AotGuestState, fpsr)], 1u << 27);
        c.jmp(back, CodeGenerator::T_NEAR);
    });
}

// The integer view of a float result is wanted: it leaves d
void OwnCompiler::ResultToGpr(u32 g, const Xmm& d) {
    const Reg64 r = R(AllocGpr(static_cast<int>(g)));
    c.vmovd(r.cvt32(), d);
    xmm_owner[d.getIdx()] = kFree;
    L(g).xmm = -1;
    L(g).gpr = static_cast<s8>(r.getIdx());
}

// The even or the odd elements (bytes, or words) of a, each alone in an element twice as large
void OwnCompiler::SplitLanes(const Xmm& x, const Xmm& a, bool words, bool odd) {
    if (odd) {
        words ? c.vpsrld(x, a, 16) : c.vpsrlw(x, a, 8);
    } else if (words) {
        c.vpslld(x, a, 16);
        c.vpsrld(x, x, 16);
    } else {
        c.vpsllw(x, a, 8);
        c.vpsrlw(x, x, 8);
    }
}

// One result per pair of neighbours: those of the first operand, then those of the second
void OwnCompiler::PairedMinMax(const InstRec& i, u32 g, int bytes, bool lower, void (CodeGenerator::*inst)(const Xmm&, const Xmm&, const Operand&)) {
    const Xmm a = ArgXmm(i, 0);
    const Xmm b = ArgXmm(i, 1);
    const Xmm x = ScratchXmm();
    const Xmm y = ScratchXmm();
    if (bytes == 4) {
        if (lower) {
            c.vpunpckldq(x, a, b);
            c.vpsrldq(y, x, 8);
            (c.*inst)(x, x, y);
            c.vmovq(DefXmm(g), x);
        } else {
            c.vshufps(x, a, b, 0x88);
            c.vshufps(y, a, b, 0xDD);
            (c.*inst)(DefXmm(g), x, y);
        }
        return;
    }
    // The results stand in the even elements
    const bool words = bytes == 2;
    if (lower) {
        c.vpunpcklqdq(x, a, b);
        SplitLanes(y, x, words, true);
        (c.*inst)(x, x, y);
        SplitLanes(x, x, words, false);
        c.vpxor(y, y, y);
    } else {
        SplitLanes(x, a, words, true);
        (c.*inst)(x, x, a);
        SplitLanes(x, x, words, false);
        SplitLanes(y, b, words, true);
        (c.*inst)(y, y, b);
        SplitLanes(y, y, words, false);
    }
    const Xmm d = DefXmm(g);
    words ? c.vpackusdw(d, x, y) : c.vpackuswb(d, x, y);
}

// Vector registers that LowerVectorOp takes: operands, scratch and destination. 0 when 4 do.
int OwnCompiler::VectorOpNeed(u16 opcode) {
    switch (static_cast<Op>(opcode)) {
    case Op::VectorLogicalVShift8: case Op::VectorLogicalVShift16: case Op::VectorArithmeticVShift16:
    case Op::VectorSignedSaturatedShiftLeft32:
        return 7;
    case Op::VectorLogicalVShift64: case Op::VectorMaxU64: case Op::VectorMinU64:
    case Op::VectorHalvingAddU8: case Op::VectorHalvingAddS8: case Op::VectorRoundingHalvingAddS8:
    case Op::VectorSignedSaturatedDoublingMultiplyHigh32: case Op::VectorSignedSaturatedDoublingMultiplyHighRounding32:
        return 6;
    case Op::VectorTranspose8:
    case Op::VectorDeinterleaveEven8: case Op::VectorDeinterleaveOdd8: case Op::VectorDeinterleaveEven16:
    case Op::VectorDeinterleaveOdd16: case Op::VectorDeinterleaveEvenLower8: case Op::VectorDeinterleaveOddLower8:
    case Op::VectorMultiplySignedWiden8: case Op::VectorMultiplyUnsignedWiden8: case Op::VectorMultiplySignedWiden16:
    case Op::VectorMultiplyUnsignedWiden16: case Op::VectorMultiplySignedWiden32: case Op::VectorMultiplyUnsignedWiden32:
    case Op::VectorSignedSaturatedDoublingMultiplyHigh16: case Op::VectorSignedSaturatedDoublingMultiplyHighRounding16:
    case Op::VectorHalvingAddS16: case Op::VectorHalvingAddU16: case Op::VectorHalvingAddS32: case Op::VectorHalvingAddU32:
    case Op::VectorRoundingHalvingAddS16: case Op::VectorRoundingHalvingAddS32: case Op::VectorRoundingHalvingAddU32:
    case Op::VectorSignedAbsoluteDifference8: case Op::VectorSignedAbsoluteDifference16: case Op::VectorSignedAbsoluteDifference32:
    case Op::VectorUnsignedAbsoluteDifference8: case Op::VectorUnsignedAbsoluteDifference16: case Op::VectorUnsignedAbsoluteDifference32:
        return 5;
    default:
        return IsPairedMinMax(opcode) ? 5 : 0;
    }
}

bool OwnCompiler::IsPairedMinMax(u16 opcode, bool* lower) {
#define PAIRED(suffix)                                                                     \
    case Op::VectorPairedMaxLower##suffix: case Op::VectorPairedMinLower##suffix:          \
        if (lower) *lower = true;                                                          \
        return true;                                                                       \
    case Op::VectorPairedMax##suffix: case Op::VectorPairedMin##suffix: return true;
    if (lower) *lower = false;
    switch (static_cast<Op>(opcode)) {
    PAIRED(S8) PAIRED(U8) PAIRED(S16) PAIRED(U16) PAIRED(S32) PAIRED(U32)
    default: return false;
    }
#undef PAIRED
}

// The upper half of the result is zero
bool OwnCompiler::IsLowerVectorOp(u16 opcode) {
    switch (static_cast<Op>(opcode)) {
    case Op::VectorDeinterleaveEvenLower8: case Op::VectorDeinterleaveOddLower8:
    case Op::VectorDeinterleaveEvenLower32: case Op::VectorDeinterleaveOddLower32:
        return true;
    default: {
        bool lower;
        return IsPairedMinMax(opcode, &lower) && lower;
    }
    }
}

// False when the operation has no code here
bool OwnCompiler::LowerVectorOp(const InstRec& i, u32 g) {
    const Op op = static_cast<Op>(i.opcode);
    constexpr u64 kLowBytes = 0x00FF00FF00FF00FFull;
    const auto bytes = [](u8 v) { return v * 0x0101010101010101ull; };

    // d = a op b with one instruction
#define BINARY(name, inst)                     \
    case Op::name: {                           \
        const Xmm a = ArgXmm(i, 0);            \
        const Xmm b = ArgXmm(i, 1);            \
        c.inst(DefXmm(g), a, b);               \
        return true;                           \
    }

    switch (op) {
    BINARY(VectorRoundingHalvingAddU8, vpavgb)
    BINARY(VectorRoundingHalvingAddU16, vpavgw)
    BINARY(VectorDeinterleaveEven64, vpunpcklqdq)
    BINARY(VectorDeinterleaveOdd64, vpunpckhqdq)

    // ---- lanes
    case Op::VectorTranspose8: case Op::VectorTranspose16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm t = ScratchXmm();
        const bool odd = (Imm(i, 2) & 1) != 0;
        if (op == Op::VectorTranspose16) {
            odd ? c.vpsrld(t, a, 16) : c.vpslld(t, b, 16);
            const Xmm d = DefXmm(g);
            odd ? c.vpblendw(d, t, b, 0xAA) : c.vpblendw(d, a, t, 0xAA);
        } else {
            const Xmm mask = ScratchXmm();
            LoadBroadcast(mask, kLowBytes);
            odd ? c.vpsrlw(t, a, 8) : c.vpsllw(t, b, 8);
            const Xmm d = DefXmm(g);
            odd ? c.vpblendvb(d, b, t, mask) : c.vpblendvb(d, t, a, mask);
        }
        return true;
    }
    case Op::VectorDeinterleaveEven8: case Op::VectorDeinterleaveOdd8:
    case Op::VectorDeinterleaveEven16: case Op::VectorDeinterleaveOdd16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm x = ScratchXmm();
        const Xmm y = ScratchXmm();
        const bool wide = op == Op::VectorDeinterleaveEven16 || op == Op::VectorDeinterleaveOdd16;
        SplitLanes(x, a, wide, op == Op::VectorDeinterleaveOdd8 || op == Op::VectorDeinterleaveOdd16);
        SplitLanes(y, b, wide, op == Op::VectorDeinterleaveOdd8 || op == Op::VectorDeinterleaveOdd16);
        const Xmm d = DefXmm(g);
        wide ? c.vpackusdw(d, x, y) : c.vpackuswb(d, x, y);
        return true;
    }
    case Op::VectorDeinterleaveEvenLower8: case Op::VectorDeinterleaveOddLower8: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm x = ScratchXmm();
        const Xmm zero = ScratchXmm();
        c.vpunpcklqdq(x, a, b);
        SplitLanes(x, x, false, op == Op::VectorDeinterleaveOddLower8);
        c.vpxor(zero, zero, zero);
        c.vpackuswb(DefXmm(g), x, zero);
        return true;
    }
    case Op::VectorDeinterleaveEvenLower32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        c.vinsertps(DefXmm(g), a, b, 0x1C);
        return true;
    }
    case Op::VectorDeinterleaveOddLower32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        c.vpunpckldq(d, a, b);
        c.vpsrldq(d, d, 8);
        return true;
    }
    case Op::VectorReverseElementsInHalfGroups8: case Op::VectorReverseElementsInWordGroups8:
    case Op::VectorReverseElementsInWordGroups16: case Op::VectorReverseElementsInLongGroups8:
    case Op::VectorReverseElementsInLongGroups16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const u8 flip = op == Op::VectorReverseElementsInHalfGroups8    ? 1
                        : op == Op::VectorReverseElementsInWordGroups8  ? 3
                        : op == Op::VectorReverseElementsInWordGroups16 ? 2
                        : op == Op::VectorReverseElementsInLongGroups8  ? 7
                                                                        : 6;
        LoadConstant(t, 0x0706050403020100ull ^ bytes(flip));
        EmitWithConstant(0x0F0E0D0C0B0A0908ull ^ bytes(flip), [this, t](const Label& at) { c.vpinsrq(t, t, qword[rip + at], 1); });
        c.vpshufb(DefXmm(g), a, t);
        return true;
    }

    // ---- products
    case Op::VectorMultiplySignedWiden8: case Op::VectorMultiplyUnsignedWiden8: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm x = ScratchXmm();
        const Xmm y = ScratchXmm();
        const bool is_signed = op == Op::VectorMultiplySignedWiden8;
        is_signed ? c.vpmovsxbw(x, a) : c.vpmovzxbw(x, a);
        is_signed ? c.vpmovsxbw(y, b) : c.vpmovzxbw(y, b);
        c.vpmullw(DefXmm(g), x, y);
        return true;
    }
    case Op::VectorMultiplySignedWiden16: case Op::VectorMultiplyUnsignedWiden16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm low = ScratchXmm();
        const Xmm high = ScratchXmm();
        c.vpmullw(low, a, b);
        op == Op::VectorMultiplySignedWiden16 ? c.vpmulhw(high, a, b) : c.vpmulhuw(high, a, b);
        c.vpunpcklwd(DefXmm(g), low, high);
        return true;
    }
    case Op::VectorMultiplySignedWiden32: case Op::VectorMultiplyUnsignedWiden32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm x = ScratchXmm();
        const Xmm y = ScratchXmm();
        c.vpmovzxdq(x, a);
        c.vpmovzxdq(y, b);
        const Xmm d = DefXmm(g);
        op == Op::VectorMultiplySignedWiden32 ? c.vpmuldq(d, x, y) : c.vpmuludq(d, x, y);
        return true;
    }
    // The high half of 2 * a * b. Only the square of the lowest value overflows: it gives the lowest value,
    // that no other product gives.
    case Op::VectorSignedSaturatedDoublingMultiplyHigh16: case Op::VectorSignedSaturatedDoublingMultiplyHighRounding16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm r = ScratchXmm();
        const Xmm t = ScratchXmm();
        if (op == Op::VectorSignedSaturatedDoublingMultiplyHighRounding16) {
            c.vpmulhrsw(r, a, b);
        } else {
            c.vpmullw(t, a, b);
            c.vpmulhw(r, a, b);
            c.vpsrlw(t, t, 15);
            c.vpaddw(r, r, r);
            c.vpor(r, r, t);
        }
        LoadBroadcast(t, 0x8000800080008000ull);
        c.vpcmpeqw(t, t, r);
        c.vptest(t, t);
        SetQcIfNonZero([this, r, t] { c.vpxor(r, r, t); });
        c.vmovdqa(DefXmm(g), r);
        return true;
    }
    case Op::VectorSignedSaturatedDoublingMultiplyHigh32: case Op::VectorSignedSaturatedDoublingMultiplyHighRounding32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm r = ScratchXmm();
        const Xmm t = ScratchXmm();
        const Xmm u = ScratchXmm();
        c.vpsrlq(t, a, 32);
        c.vpsrlq(u, b, 32);
        c.vpmuldq(t, t, u);  // lanes 1 and 3
        c.vpmuldq(r, a, b);  // lanes 0 and 2
        c.vpaddq(t, t, t);
        c.vpaddq(r, r, r);
        if (op == Op::VectorSignedSaturatedDoublingMultiplyHighRounding32) {
            LoadBroadcast(u, u64{1} << 31);
            c.vpaddq(t, t, u);
            c.vpaddq(r, r, u);
        }
        c.vpsrlq(r, r, 32);
        c.vpblendw(r, r, t, 0xCC);
        LoadBroadcast(u, 0x8000000080000000ull);
        c.vpcmpeqd(t, u, r);
        c.vptest(t, t);
        SetQcIfNonZero([this, r, t] { c.vpxor(r, r, t); });
        c.vmovdqa(DefXmm(g), r);
        return true;
    }

    // ---- halving, absolute values and differences
    case Op::VectorHalvingAddU8: case Op::VectorHalvingAddS8: case Op::VectorRoundingHalvingAddS8: {
        // vpavgb rounds up and takes unsigned bytes: complements make it round down, the sign bit
        // flipped makes it take signed ones
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm x = ScratchXmm();
        const Xmm y = ScratchXmm();
        const Xmm flip = ScratchXmm();
        LoadBroadcast(flip, bytes(op == Op::VectorHalvingAddU8 ? 0xFF : op == Op::VectorHalvingAddS8 ? 0x7F : 0x80));
        c.vpxor(x, a, flip);
        c.vpxor(y, b, flip);
        c.vpavgb(x, x, y);
        c.vpxor(DefXmm(g), x, flip);
        return true;
    }
    case Op::VectorHalvingAddS16: case Op::VectorHalvingAddU16: case Op::VectorHalvingAddS32: case Op::VectorHalvingAddU32:
    case Op::VectorRoundingHalvingAddS16: case Op::VectorRoundingHalvingAddS32: case Op::VectorRoundingHalvingAddU32: {
        // Down: (a & b) + ((a ^ b) >> 1). Up: (a | b) - ((a ^ b) >> 1).
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm base_bits = ScratchXmm();
        const Xmm half = ScratchXmm();
        const bool up = op == Op::VectorRoundingHalvingAddS16 || op == Op::VectorRoundingHalvingAddS32 ||
                        op == Op::VectorRoundingHalvingAddU32;
        const bool words = op == Op::VectorHalvingAddS16 || op == Op::VectorHalvingAddU16 || op == Op::VectorRoundingHalvingAddS16;
        const bool is_unsigned = op == Op::VectorHalvingAddU16 || op == Op::VectorHalvingAddU32 || op == Op::VectorRoundingHalvingAddU32;
        c.vpxor(half, a, b);
        up ? c.vpor(base_bits, a, b) : c.vpand(base_bits, a, b);
        const Xmm d = DefXmm(g);
        if (words) {
            is_unsigned ? c.vpsrlw(half, half, 1) : c.vpsraw(half, half, 1);
            up ? c.vpsubw(d, base_bits, half) : c.vpaddw(d, base_bits, half);
        } else {
            is_unsigned ? c.vpsrld(half, half, 1) : c.vpsrad(half, half, 1);
            up ? c.vpsubd(d, base_bits, half) : c.vpaddd(d, base_bits, half);
        }
        return true;
    }
    case Op::VectorAbs8: case Op::VectorAbs16: case Op::VectorAbs32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm d = DefXmm(g);
        op == Op::VectorAbs8 ? c.vpabsb(d, a) : op == Op::VectorAbs16 ? c.vpabsw(d, a) : c.vpabsd(d, a);
        return true;
    }
    case Op::VectorUnsignedAbsoluteDifference8: case Op::VectorUnsignedAbsoluteDifference16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm x = ScratchXmm();
        const Xmm y = ScratchXmm();
        const bool words = op == Op::VectorUnsignedAbsoluteDifference16;
        words ? c.vpsubusw(x, a, b) : c.vpsubusb(x, a, b);
        words ? c.vpsubusw(y, b, a) : c.vpsubusb(y, b, a);
        c.vpor(DefXmm(g), x, y);
        return true;
    }
#define ABS_DIFFERENCE(name, max, min, sub)    \
    case Op::name: {                           \
        const Xmm a = ArgXmm(i, 0);            \
        const Xmm b = ArgXmm(i, 1);            \
        const Xmm x = ScratchXmm();            \
        const Xmm y = ScratchXmm();            \
        c.max(x, a, b);                        \
        c.min(y, a, b);                        \
        c.sub(DefXmm(g), x, y);                \
        return true;                           \
    }
    ABS_DIFFERENCE(VectorSignedAbsoluteDifference8, vpmaxsb, vpminsb, vpsubb)
    ABS_DIFFERENCE(VectorSignedAbsoluteDifference16, vpmaxsw, vpminsw, vpsubw)
    ABS_DIFFERENCE(VectorSignedAbsoluteDifference32, vpmaxsd, vpminsd, vpsubd)
    ABS_DIFFERENCE(VectorUnsignedAbsoluteDifference32, vpmaxud, vpminud, vpsubd)
#undef ABS_DIFFERENCE
    case Op::VectorMaxU64: case Op::VectorMinU64: case Op::VectorMaxS64: case Op::VectorMinS64: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm greater = ScratchXmm();
        if (op == Op::VectorMaxS64 || op == Op::VectorMinS64) {
            c.vpcmpgtq(greater, a, b);
        } else {
            const Xmm sign = ScratchXmm();
            const Xmm x = ScratchXmm();
            LoadBroadcast(sign, u64{1} << 63);
            c.vpxor(x, a, sign);
            c.vpxor(sign, b, sign);
            c.vpcmpgtq(greater, x, sign);
        }
        const Xmm d = DefXmm(g);
        op == Op::VectorMaxS64 || op == Op::VectorMaxU64 ? c.vpblendvb(d, b, a, greater) : c.vpblendvb(d, a, b, greater);
        return true;
    }

    // ---- saturating sums: they differ from the plain sum when a lane saturates
#define SATURATED(name, saturated, plain)      \
    case Op::name: {                           \
        const Xmm a = ArgXmm(i, 0);            \
        const Xmm b = ArgXmm(i, 1);            \
        const Xmm wrap = ScratchXmm();         \
        c.plain(wrap, a, b);                   \
        const Xmm d = DefXmm(g);               \
        c.saturated(d, a, b);                  \
        c.vpxor(wrap, wrap, d);                \
        c.vptest(wrap, wrap);                  \
        SetQcIfNonZero();                      \
        return true;                           \
    }
    SATURATED(VectorSignedSaturatedAdd8, vpaddsb, vpaddb)
    SATURATED(VectorSignedSaturatedAdd16, vpaddsw, vpaddw)
    SATURATED(VectorSignedSaturatedSub8, vpsubsb, vpsubb)
    SATURATED(VectorSignedSaturatedSub16, vpsubsw, vpsubw)
    SATURATED(VectorUnsignedSaturatedAdd8, vpaddusb, vpaddb)
    SATURATED(VectorUnsignedSaturatedAdd16, vpaddusw, vpaddw)
    SATURATED(VectorUnsignedSaturatedSub8, vpsubusb, vpsubb)
    SATURATED(VectorUnsignedSaturatedSub16, vpsubusw, vpsubw)
#undef SATURATED

    // ---- pairs of neighbours
    case Op::VectorPairedAddUnsignedWiden8: case Op::VectorPairedAddSignedWiden8: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm ones = ScratchXmm();
        LoadBroadcast(ones, bytes(1));
        // The first operand is unsigned, the second one signed
        const Xmm d = DefXmm(g);
        op == Op::VectorPairedAddUnsignedWiden8 ? c.vpmaddubsw(d, a, ones) : c.vpmaddubsw(d, ones, a);
        return true;
    }
    case Op::VectorPairedAddSignedWiden16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm ones = ScratchXmm();
        LoadBroadcast(ones, 0x0001000100010001ull);
        c.vpmaddwd(DefXmm(g), a, ones);
        return true;
    }
    case Op::VectorPairedAddUnsignedWiden16: case Op::VectorPairedAddUnsignedWiden32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm even = ScratchXmm();
        const Xmm odd = ScratchXmm();
        const bool words = op == Op::VectorPairedAddUnsignedWiden16;
        c.vpxor(odd, odd, odd);
        c.vpblendw(even, a, odd, words ? 0xAA : 0xCC);
        words ? c.vpsrld(odd, a, 16) : c.vpsrlq(odd, a, 32);
        const Xmm d = DefXmm(g);
        words ? c.vpaddd(d, even, odd) : c.vpaddq(d, even, odd);
        return true;
    }
    case Op::VectorPairedAddSignedWiden32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm even = ScratchXmm();
        const Xmm odd = ScratchXmm();
        c.vpshufd(even, a, 0x08);
        c.vpshufd(odd, a, 0x0D);
        c.vpmovsxdq(even, even);
        c.vpmovsxdq(odd, odd);
        c.vpaddq(DefXmm(g), even, odd);
        return true;
    }
    case Op::VectorPairedAdd16: case Op::VectorPairedAdd32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm b = ArgXmm(i, 1);
        const Xmm d = DefXmm(g);
        op == Op::VectorPairedAdd16 ? c.vphaddw(d, a, b) : c.vphaddd(d, a, b);
        return true;
    }
#define PAIRED(suffix, max, min)                                                                                      \
    case Op::VectorPairedMax##suffix: PairedMinMax(i, g, Type##suffix, false, &CodeGenerator::max); return true; \
    case Op::VectorPairedMin##suffix: PairedMinMax(i, g, Type##suffix, false, &CodeGenerator::min); return true; \
    case Op::VectorPairedMaxLower##suffix: PairedMinMax(i, g, Type##suffix, true, &CodeGenerator::max); return true; \
    case Op::VectorPairedMinLower##suffix: PairedMinMax(i, g, Type##suffix, true, &CodeGenerator::min); return true;
    enum : int { TypeS8 = 1, TypeU8 = 1, TypeS16 = 2, TypeU16 = 2, TypeS32 = 4, TypeU32 = 4 };
    PAIRED(S8, vpmaxsb, vpminsb)
    PAIRED(U8, vpmaxub, vpminub)
    PAIRED(S16, vpmaxsw, vpminsw)
    PAIRED(U16, vpmaxuw, vpminuw)
    PAIRED(S32, vpmaxsd, vpminsd)
    PAIRED(U32, vpmaxud, vpminud)
#undef PAIRED
    case Op::VectorReduceAdd8: case Op::VectorReduceAdd16: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm t = ScratchXmm();
        const Xmm sum = ScratchXmm();
        if (op == Op::VectorReduceAdd8) {
            c.vpxor(t, t, t);
            c.vpsadbw(sum, a, t);
            c.vpsrldq(t, sum, 8);
            c.vpaddb(sum, sum, t);
            c.vpslldq(sum, sum, 15);
            c.vpsrldq(DefXmm(g), sum, 15);
        } else {
            c.vpsrldq(sum, a, 8);
            c.vpaddw(sum, sum, a);
            c.vphaddw(sum, sum, sum);
            c.vphaddw(sum, sum, sum);
            c.vpslldq(sum, sum, 14);
            c.vpsrldq(DefXmm(g), sum, 14);
        }
        return true;
    }

    // ---- shifts
    case Op::VectorLogicalShiftLeft8: case Op::VectorLogicalShiftRight8: {
        const u8 s = static_cast<u8>(Imm(i, 1));
        const Xmm a = ArgXmm(i, 0);
        const Xmm mask = ScratchXmm();
        const Xmm t = ScratchXmm();
        const bool left = op == Op::VectorLogicalShiftLeft8;
        LoadBroadcast(mask, bytes(s > 7 ? 0 : static_cast<u8>(left ? 0xFF << s : 0xFF >> s)));
        left ? c.vpsllw(t, a, s) : c.vpsrlw(t, a, s);
        c.vpand(DefXmm(g), t, mask);
        return true;
    }
    case Op::VectorArithmeticShiftRight8: {
        const u8 s = std::min<u8>(static_cast<u8>(Imm(i, 1)), 7);
        const Xmm a = ArgXmm(i, 0);
        const Xmm mask = ScratchXmm();
        const Xmm t = ScratchXmm();
        LoadBroadcast(mask, bytes(static_cast<u8>(0xFF >> s)));
        c.vpsrlw(t, a, s);
        c.vpand(t, t, mask);
        LoadBroadcast(mask, bytes(static_cast<u8>(0x80 >> s)));  // where the sign is now
        c.vpxor(t, t, mask);
        c.vpsubb(DefXmm(g), t, mask);
        return true;
    }
    case Op::VectorArithmeticShiftRight64: {
        const u8 s = std::min<u8>(static_cast<u8>(Imm(i, 1)), 63);
        const Xmm a = ArgXmm(i, 0);
        const Xmm sign = ScratchXmm();
        const Xmm t = ScratchXmm();
        c.vpxor(sign, sign, sign);
        c.vpcmpgtq(sign, sign, a);
        c.vpsllq(sign, sign, static_cast<u8>(64 - s));  // 64 clears
        c.vpsrlq(t, a, s);
        c.vpor(DefXmm(g), t, sign);
        return true;
    }
    case Op::VectorLogicalVShift64: {
        // The low byte of the count shifts left, that of its opposite shifts right: when one of them is
        // in range, the other is 0 or too large, which clears
        const Xmm a = ArgXmm(i, 0);
        const Xmm counts = ArgXmm(i, 1);
        const Xmm shift = ScratchXmm();
        const Xmm left = ScratchXmm();
        const Xmm right = ScratchXmm();
        c.vpsllq(shift, counts, 56);
        c.vpxor(right, right, right);
        c.vpsubq(right, right, shift);
        c.vpsrlq(shift, shift, 56);
        c.vpsrlq(right, right, 56);
        c.vpsllvq(left, a, shift);
        c.vpsrlvq(right, a, right);
        c.vpor(DefXmm(g), left, right);
        return true;
    }
    case Op::VectorLogicalVShift16: case Op::VectorArithmeticVShift16: {
        // As for 32 bits, first the even lanes, then the odd ones. A lane shifts left at the top of
        // its 32 bits and right at the bottom: nothing of its neighbour enters.
        const Xmm a = ArgXmm(i, 0);
        const Xmm counts = ArgXmm(i, 1);
        const Xmm shift = ScratchXmm();
        const Xmm zero = ScratchXmm();
        const Xmm t = ScratchXmm();
        const Xmm sum = ScratchXmm();
        const bool is_signed = op == Op::VectorArithmeticVShift16;
        const auto right = [&] {
            c.vpsubd(shift, zero, shift);
            if (is_signed) {  // a count too large fills with the sign: not for a left shift
                c.vpsravd(t, t, shift);
                c.vpsrad(shift, shift, 31);
                c.vpandn(t, shift, t);
            } else {
                c.vpsrlvd(t, t, shift);
            }
        };
        c.vpxor(zero, zero, zero);
        c.vpslld(shift, counts, 24);
        c.vpsrad(shift, shift, 24);
        c.vpslld(t, a, 16);
        c.vpsllvd(sum, t, shift);
        c.vpsrld(sum, sum, 16);
        is_signed ? c.vpsrad(t, t, 16) : c.vpsrld(t, t, 16);
        right();
        c.vpblendw(t, t, zero, 0xAA);
        c.vpor(sum, sum, t);
        c.vpslld(shift, counts, 8);
        c.vpsrad(shift, shift, 24);
        c.vpblendw(t, zero, a, 0xAA);
        c.vpsllvd(t, t, shift);
        c.vpor(sum, sum, t);
        is_signed ? c.vpsrad(t, a, 16) : c.vpsrld(t, a, 16);
        right();
        c.vpslld(t, t, 16);
        c.vpor(DefXmm(g), sum, t);
        return true;
    }
    case Op::VectorLogicalVShift8: {
        // A left shift is a product with 1 << count; a right shift by n is the high byte of one with
        // 1 << (8 - n). vpshufb gives 0 for a count above 127: the sum makes those of 16 and more so.
        const Xmm a = ArgXmm(i, 0);
        const Xmm counts = ArgXmm(i, 1);
        const Xmm factor = ScratchXmm();
        const Xmm t = ScratchXmm();
        const Xmm u = ScratchXmm();
        const Xmm sum = ScratchXmm();
        const auto factors = [&](const Xmm& from, u64 table) {
            LoadBroadcast(t, bytes(112));
            c.vpaddusb(factor, from, t);
            LoadConstant(t, table);
            c.vpshufb(factor, t, factor);
        };
        factors(counts, 0x8040201008040201ull);
        c.vpmullw(sum, a, factor);
        LoadBroadcast(t, kLowBytes);
        c.vpand(sum, sum, t);
        c.vpandn(u, t, a);
        c.vpsrlw(factor, factor, 8);
        c.vpmullw(u, u, factor);
        c.vpor(sum, sum, u);
        c.vpxor(t, t, t);
        c.vpsubb(factor, t, counts);
        factors(factor, 0x0204081020408000ull);  // none for 0, done above
        LoadBroadcast(t, kLowBytes);
        c.vpand(u, a, t);
        c.vpand(t, factor, t);
        c.vpmullw(u, u, t);
        c.vpsrlw(u, u, 8);
        c.vpor(sum, sum, u);
        c.vpsrlw(u, a, 8);
        c.vpsrlw(factor, factor, 8);
        c.vpmullw(u, u, factor);
        LoadBroadcast(t, kLowBytes);
        c.vpandn(u, t, u);
        c.vpor(DefXmm(g), sum, u);
        return true;
    }
    case Op::VectorSignedSaturatedShiftLeft32: {
        const Xmm a = ArgXmm(i, 0);
        const Xmm counts = ArgXmm(i, 1);
        const Xmm shift = ScratchXmm();
        const Xmm r = ScratchXmm();
        const Xmm t = ScratchXmm();
        const Xmm lost = ScratchXmm();
        c.vpslld(shift, counts, 24);
        c.vpsrad(shift, shift, 24);
        c.vpsllvd(r, a, shift);
        c.vpsravd(lost, r, shift);
        c.vpcmpeqd(lost, lost, a);  // the same value comes back when no bit was lost
        c.vpsrad(t, shift, 31);
        c.vpor(lost, lost, t);      // right shifts lose none
        c.vpxor(t, t, t);
        c.vpsubd(t, t, shift);
        c.vpsravd(t, a, t);
        c.vblendvps(r, r, t, shift);
        c.vpcmpeqd(t, t, t);
        c.vpxor(lost, lost, t);
        c.vptest(lost, lost);
        SetQcIfNonZero([this, a, shift, r, t, lost] {
            c.vpcmpeqd(shift, shift, shift);
            c.vpsrld(shift, shift, 1);
            c.vpsrad(t, a, 31);
            c.vpxor(t, t, shift);
            c.vblendvps(r, r, t, lost);
        });
        c.vmovdqa(DefXmm(g), r);
        return true;
    }

    // ---- half precision: a NaN goes to the C++ code, before the host sees a signalling one
    case Op::FPHalfToSingle: {
        const Reg64 a = ArgGpr(i, 0);
        const Reg64 t = ScratchGpr();
        const Xmm d = DefXmm(g);
        Label cold, back;
        c.movzx(t.cvt32(), a.cvt16());
        c.vmovd(d, t.cvt32());
        c.and_(t.cvt32(), 0x7FFF);
        c.cmp(t.cvt32(), 0x7C00);
        c.ja(cold, CodeGenerator::T_NEAR);
        c.vcvtph2ps(d, d);
        c.L(back);
        IrCold(cold, back, {{IrArg::kGpr, a.getIdx(), 0, 0}, {IrArg::kImm, -1, Imm(i, 1), 16}}, d.getIdx(), 2, IrOpInfo(i.opcode));
        if (!xmm_class[Pos(g)]) ResultToGpr(g, d);
        return true;
    }
    case Op::FPSingleToHalf: {
        if (Imm(i, 1) != 0) return false;  // not to nearest
        const Xmm a = ArgXmm(i, 0);
        const Xmm x = ScratchXmm();
        const Reg64 d = DefGpr(g);
        Label cold, back;
        c.vmovd(d.cvt32(), a);
        c.vmovd(x, d.cvt32());  // nothing else may convert, nor signal
        c.add(d.cvt32(), d.cvt32());
        c.cmp(d.cvt32(), 0xFF000000u);
        c.ja(cold, CodeGenerator::T_NEAR);
        c.vcvtps2ph(x, x, 0);
        c.vmovd(d.cvt32(), x);
        c.L(back);
        IrCold(cold, back, {{IrArg::kXmm64, a.getIdx(), 0, 0}, {IrArg::kImm, -1, 0, 16}}, d.getIdx(), 3, IrOpInfo(i.opcode));
        return true;
    }
    default:
        return false;
    }
#undef BINARY
}

}  // namespace NxCpu::Aot::Internal::X64
#endif
