// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <numbers>
#include <optional>

#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"

namespace Shader::Ampere {
namespace {

using Maxwell::BooleanOp;
using Maxwell::FPCompareOp;

/// Rounds a float to the nearest half (ties to even), kept as a float: a multiple of the half
/// quantum of its exponent (2^-24 for half denormals), infinity past the half range. This is
/// arithmetic because drivers may fold unpackHalf2x16(packHalf2x16(x)) to x.
IR::F32 RoundToHalf(IR::IREmitter& ir, const IR::F32& value) {
    const IR::U32 exponent = ir.BitFieldExtract(ir.BitCast<IR::U32>(value), ir.Imm32(23), ir.Imm32(8));
    const IR::U32 quantum_exponent = ir.UMax(exponent, ir.Imm32(127 - 14)); // half quantum: 2^(e - 10)
    const IR::F32 inverse = ir.BitCast<IR::F32>(
        IR::U32{ir.ShiftLeftLogical(ir.ISub(ir.Imm32(2 * 127 + 10), quantum_exponent), ir.Imm32(23))});
    const IR::F32 quantum = ir.BitCast<IR::F32>(
        IR::U32{ir.ShiftLeftLogical(ir.ISub(quantum_exponent, ir.Imm32(10)), ir.Imm32(23))});
    const IR::FpControl exact{.no_contraction = true, .rounding = IR::FpRounding::RN,
                              .fmz_mode = IR::FmzMode::DontCare};
    const IR::F32 rounded{ir.FPMul(ir.FPRoundEven(ir.FPMul(value, inverse, exact)), quantum, exact)};
    const IR::F32 infinity{ir.BitCast<IR::F32>(IR::U32{
        ir.BitwiseOr(ir.BitwiseAnd(ir.BitCast<IR::U32>(value), ir.Imm32(0x80000000u)), ir.Imm32(0x7f800000u))})};
    return IR::F32{ir.Select(ir.FPGreaterThanEqual(ir.FPAbs(rounded), ir.Imm32(65536.0f)), infinity, rounded)};
}

/// Forms whose second source is operand B; the others (2, 3, 7) hold it in operand C
bool SecondInB(uint32_t form) {
    return form == 1 || form == 4 || form == 5 || form == 6;
}

} // Anonymous namespace

void Visitor::FADD() {
    // Bits: 77 .SAT, 78-79 rounding, 80 .FTZ
    const IR::F32 a = FA();
    const IR::F32 b = SecondInB(Form()) ? FB() : FC();
    IR::F32 value = ir.FPAdd(a, b, FpControl(78, Bit(80)));
    if (Bit(77)) {
        value = ir.FPSaturate(value);
    }
    F(Dst(), value);
}

void Visitor::FMUL() {
    // Bits: 76 .FMZ (a zero factor gives zero), 77 .SAT, 78-79 rounding, 80 .FTZ, 84-86 the
    // result scale (.PDIV: 1 D8, 2 D4, 3 D2, 4 none, 5 M2, 6 M4, 7 M8), a power of two
    static constexpr float scales[8]{0.0f, 0.125f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f};
    const uint32_t scale = Bits(84, 3);
    Require(scale != 0, "FMUL scale");
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    IR::F32 value = ir.FPMul(a, b, FpControl(78, Bit(80) || Bit(76)));
    if (scale != 4) {
        value = ir.FPMul(value, ir.Imm32(scales[scale]), FpControl(78, Bit(80) || Bit(76)));
    }
    if (Bit(76)) {
        const IR::F32 zero = ir.Imm32(0.0f);
        const IR::U1 any_zero = ir.LogicalOr(ir.FPEqual(a, zero), ir.FPEqual(b, zero));
        value = IR::F32{ir.Select(any_zero, zero, value)};
    }
    if (Bit(77)) {
        value = ir.FPSaturate(value);
    }
    F(Dst(), value);
}

void Visitor::FFMA() {
    // Bits: 76 .FMZ, 77 .SAT, 78-79 rounding, 80 .FTZ
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    const IR::F32 c = FC();
    IR::F32 value = ir.FPFma(a, b, c, FpControl(78, Bit(80) || Bit(76)));
    if (Bit(76)) {
        const IR::F32 zero = ir.Imm32(0.0f);
        const IR::U1 any_zero = ir.LogicalOr(ir.FPEqual(a, zero), ir.FPEqual(b, zero));
        value = IR::F32{ir.Select(any_zero, c, value)};
    }
    if (Bit(77)) {
        value = ir.FPSaturate(value);
    }
    F(Dst(), value);
}

void Visitor::FMNMX() {
    // Bits: 80 .FTZ, 81 .NAN (a NaN operand gives NaN), 82 .XORSIGN, 87-90 the minimum predicate
    Require(!Bit(81) && !Bit(82), "FMNMX NaN or xorsign mode");
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    const IR::FpControl control{.no_contraction = false,
                                .rounding = IR::FpRounding::DontCare,
                                .fmz_mode = Bit(80) ? IR::FmzMode::FTZ : IR::FmzMode::None};
    const PredOperand min_pred = PredAt(87, 90);
    if (min_pred.index == 7) {
        F(Dst(), min_pred.negated ? ir.FPMax(a, b, control) : ir.FPMin(a, b, control));
        return;
    }
    const IR::F32 min = ir.FPMin(a, b, control);
    const IR::F32 max = ir.FPMax(a, b, control);
    F(Dst(), IR::F32{ir.Select(Pred(min_pred), min, max)});
}

void Visitor::FSETP() {
    // Bits: 74-75 combining operation, 76-79 comparison, 80 .FTZ, 81-83 and 84-86 the results,
    // 87-90 the predicate combined
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    const IR::FpControl control{.no_contraction = false,
                                .rounding = IR::FpRounding::DontCare,
                                .fmz_mode = Bit(80) ? IR::FmzMode::FTZ : IR::FmzMode::None};
    Require(Bits(74, 2) != 3, "FSETP combining operation");
    const auto bop = static_cast<BooleanOp>(Bits(74, 2));
    const IR::U1 cmp = Maxwell::FloatingPointCompare(ir, a, b, static_cast<FPCompareOp>(Bits(76, 4)), control);
    const IR::U1 pred = Pred(PredAt(87, 90));
    SetPred(81, Maxwell::PredicateCombine(ir, cmp, pred, bop));
    SetPred(84, Maxwell::PredicateCombine(ir, ir.LogicalNot(cmp), pred, bop));
}

void Visitor::FSET() {
    // FSET.BF: 1.0 when the comparison combined with the predicate holds, else 0.0
    Require(Bits(74, 2) != 3, "FSET combining operation");
    Require(Bits(81, 6) == 0, "FSET predicate results");
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    const IR::FpControl control{.no_contraction = false,
                                .rounding = IR::FpRounding::DontCare,
                                .fmz_mode = Bit(80) ? IR::FmzMode::FTZ : IR::FmzMode::None};
    const IR::U1 cmp = Maxwell::FloatingPointCompare(ir, a, b, static_cast<FPCompareOp>(Bits(76, 4)), control);
    const IR::U1 result =
        Maxwell::PredicateCombine(ir, cmp, Pred(PredAt(87, 90)), static_cast<BooleanOp>(Bits(74, 2)));
    F(Dst(), IR::F32{ir.Select(result, ir.Imm32(1.0f), ir.Imm32(0.0f))});
}

void Visitor::FSEL() {
    // Operands take their negate and absolute modifiers before the selection
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    F(Dst(), IR::F32{ir.Select(Pred(PredAt(87, 90)), a, b)});
}

void Visitor::MUFU() {
    // Bits: 73 a half source, 74-79 the function
    Require(!Bit(73), "MUFU half source");
    const IR::F32 value = FB();
    // SIN and COS take the angle in turns: the compiler multiplies by 1 / 2pi first
    const auto radians = [&] { return ir.FPMul(value, ir.Imm32(2.0f * std::numbers::pi_v<float>)); };
    IR::F32 result;
    switch (Bits(74, 6)) {
    case 0:
        result = ir.FPCos(radians());
        break;
    case 1:
        result = ir.FPSin(radians());
        break;
    case 2:
        result = ir.FPExp2(value);
        break;
    case 3:
        result = ir.FPLog2(value);
        break;
    case 4:
        result = ir.FPRecip(value);
        break;
    case 5:
        result = ir.FPRecipSqrt(value);
        break;
    case 8:
        result = ir.FPSqrt(value);
        break;
    default:
        Unsupported("MUFU function");
    }
    F(Dst(), result);
}

void Visitor::FRND() {
    // Bits: 75-76 result size, 78-79 rounding, 80 .FTZ, 84-85 source size (2: 32 bits)
    Require(Bits(75, 2) == 2 && Bits(84, 2) == 2, "FRND size");
    const IR::F32 value = FB();
    const IR::FpControl control{.no_contraction = false,
                                .rounding = IR::FpRounding::DontCare,
                                .fmz_mode = Bit(80) ? IR::FmzMode::FTZ : IR::FmzMode::None};
    IR::F32 result;
    switch (Bits(78, 2)) {
    case 0:
        result = IR::F32{ir.FPRoundEven(value, control)};
        break;
    case 1:
        result = IR::F32{ir.FPFloor(value, control)};
        break;
    case 2:
        result = IR::F32{ir.FPCeil(value, control)};
        break;
    default:
        result = IR::F32{ir.FPTrunc(value, control)};
        break;
    }
    F(Dst(), result);
}

namespace {

IR::F32 RoundToIntegral(IR::IREmitter& ir, const IR::F32& value, uint32_t mode, bool ftz) {
    const IR::FpControl control{.no_contraction = true,
                                .rounding = IR::FpRounding::DontCare,
                                .fmz_mode = ftz ? IR::FmzMode::FTZ : IR::FmzMode::None};
    switch (mode) {
    case 0:
        return IR::F32{ir.FPRoundEven(value, control)};
    case 1:
        return IR::F32{ir.FPFloor(value, control)};
    case 2:
        return IR::F32{ir.FPCeil(value, control)};
    default:
        return IR::F32{ir.FPTrunc(value, control)};
    }
}

/// A denormal becomes a zero of the same sign, as an instruction's .FTZ does to its inputs.
IR::F32 FlushDenormal(IR::IREmitter& ir, const IR::F32& value) {
    const IR::U32 bits = ir.BitCast<IR::U32>(value);
    const IR::U1 denormal = ir.IEqual(ir.BitwiseAnd(bits, ir.Imm32(0x7f800000u)), ir.Imm32(0));
    const IR::U32 sign = ir.BitwiseAnd(bits, ir.Imm32(0x80000000u));
    return ir.BitCast<IR::F32>(IR::U32{ir.Select(denormal, sign, bits)});
}

/// Saturating conversion of a float32 already rounded to an integral value. NaN gives 0 at every
/// result size (checked on an RTX 3000 card: F2I.S8 of a NaN is 0).
IR::U32 SaturateToInteger(IR::IREmitter& ir, const IR::F32& rounded, uint32_t bits, bool is_signed) {
    if (bits < 32) {
        const double max = is_signed ? double((1u << (bits - 1)) - 1) : double((1u << bits) - 1);
        const double min = is_signed ? -double(1u << (bits - 1)) : 0.0;
        const IR::F32 min_value = ir.Imm32(static_cast<float>(min));
        const IR::F32 safe = IR::F32{ir.Select(ir.FPIsNan(rounded), ir.Imm32(0.0f), rounded)};
        const IR::F32 clamped = ir.FPClamp(safe, min_value, ir.Imm32(static_cast<float>(max)));
        return IR::U32{is_signed ? ir.ConvertFToS(32, clamped) : ir.ConvertFToU(32, clamped)};
    }
    // 2^31 and 2^32 are not representable in the result; select the saturated value instead
    const float limit = is_signed ? 0x1p31f : 0x1p32f;
    const float below_limit = is_signed ? 0x1.fffffep30f : 0x1.fffffep31f;
    const float min = is_signed ? -0x1p31f : 0.0f;
    const IR::U1 at_limit = ir.FPGreaterThanEqual(rounded, ir.Imm32(limit));
    const IR::U1 replaced = ir.LogicalOr(ir.FPIsNan(rounded), at_limit);
    const IR::F32 safe = IR::F32{ir.Select(replaced, ir.Imm32(0.0f), rounded)};
    const IR::F32 clamped = ir.FPClamp(safe, ir.Imm32(min), ir.Imm32(below_limit));
    const IR::U32 converted{is_signed ? ir.ConvertFToS(32, clamped) : ir.ConvertFToU(32, clamped)};
    const IR::U32 saturated = ir.Imm32(is_signed ? 0x7fffffffu : 0xffffffffu);
    return IR::U32{ir.Select(at_limit, saturated, converted)};
}

} // Anonymous namespace

void Visitor::F2I() {
    // Bits: 72 signed, 75-76 result size (0: 8 bits ... 2: 32 bits), 77 .NTZ, 78-79 rounding,
    // 80 .FTZ, 84-85 source size (1: 16 bits, 2: 32 bits)
    Require(Bits(84, 2) == 2, "F2I source size");
    Require(Bits(75, 2) <= 2, "F2I result size");
    const uint32_t bits = 8u << Bits(75, 2);
    const IR::F32 source = Bit(80) ? FlushDenormal(ir, FB()) : FB();
    const IR::F32 rounded = RoundToIntegral(ir, source, Bits(78, 2), Bit(80));
    X(Dst(), SaturateToInteger(ir, rounded, bits, Bit(72)));
}

void Visitor::F2IP() {
    // F2IP.U8.F32 Rd, Ra, Rb, Rc: Rb as an unsigned byte in bits 0-7 and Ra in bits 8-15, saturated
    // with the rounding at 78-79; the upper half is cleared (Rc is RZ in every program seen)
    Require(Bits(64, 8) == 0xff && Bits(72, 2) == 0 && Bits(74, 4) == 1, "F2IP format");
    const auto to_byte = [&](IR::Reg reg) {
        const IR::F32 rounded = RoundToIntegral(ir, F(reg), Bits(78, 2), true);
        return SaturateToInteger(ir, rounded, 8, false);
    };
    const IR::U32 low = to_byte(VReg(32));
    const IR::U32 high = to_byte(VReg(24));
    X(Dst(), ir.BitwiseOr(low, ir.ShiftLeftLogical(high, ir.Imm32(8))));
}

void Visitor::I2F() {
    // Bits: 60-61 the byte or half of a narrow source, 74 signed, 75-76 result size (2: 32 bits),
    // 78-79 rounding, 84-85 source size (0: 8 bits, 1: 16 bits, 2: 32 bits)
    Require(Bits(75, 2) == 2, "I2F result size");
    const uint32_t source_size = Bits(84, 2);
    Require(source_size <= 2, "I2F source size");
    const bool is_signed = Bit(74);
    IR::U32 value = B();
    if (source_size < 2) {
        const uint32_t width = 8u << source_size;
        const uint32_t offset = Bits(60, 2) * width;
        Require(offset + width <= 32, "I2F source part");
        value = ir.BitFieldExtract(value, ir.Imm32(offset), ir.Imm32(width), is_signed);
    }
    const IR::FpControl control{.no_contraction = true, .rounding = Rounding(78), .fmz_mode = IR::FmzMode::DontCare};
    F(Dst(), IR::F32{is_signed ? ir.ConvertSToF(32, 32, value, control) : ir.ConvertUToF(32, 32, value, control)});
}

void Visitor::I2FP() {
    // I2FP.F32.{S32,U32}: bit 74 signed, 78-79 rounding
    const IR::U32 value = B();
    const IR::FpControl control{.no_contraction = true, .rounding = Rounding(78), .fmz_mode = IR::FmzMode::DontCare};
    F(Dst(), IR::F32{Bit(74) ? ir.ConvertSToF(32, 32, value, control) : ir.ConvertUToF(32, 32, value, control)});
}

void Visitor::F2F() {
    // Only F32 to F16 (scalar), rounded to nearest even, in the low half of the result
    Require(Bits(75, 2) == 1 && Bits(84, 2) == 2, "F2F size");
    Require(Bits(78, 2) == 0, "F2F rounding");
    const IR::F32 value = FB();
    X(Dst(), ir.BitwiseAnd(ir.PackHalf2x16(ir.CompositeConstruct(value, ir.Imm32(0.0f))), ir.Imm32(0xffff)));
}

void Visitor::F2FP() {
    // F2FP.PACK_AB Rd, Ra, Rb: Rb converted to half in bits 0-15, Ra in bits 16-31 (bit 78 clear)
    Require(!Bit(78), "F2FP.MERGE_C");
    Require(Bits(79, 2) == 0, "F2FP rounding");
    const IR::F32 a = FA();
    const IR::F32 b = FB();
    const IR::Value pair = ir.CompositeConstruct(b, a);
    X(Dst(), ir.PackHalf2x16(pair));
}

namespace {

/// A half denormal (below 2^-14) becomes a zero of the same sign, as the half .FTZ does
IR::F32 FlushHalfDenormal(IR::IREmitter& ir, const IR::F32& value) {
    const IR::U32 sign{ir.BitwiseAnd(ir.BitCast<IR::U32>(value), ir.Imm32(0x80000000u))};
    return IR::F32{ir.Select(ir.FPLessThan(ir.FPAbs(value), ir.Imm32(0x1p-14f)), ir.BitCast<IR::F32>(sign), value)};
}

/// Rounds a result to half; with .FTZ a result whose exact value is below 2^-14 gives zero, even
/// when it would round up to 2^-14 (RTX bench: 2^-14 * 0x3bff gives 0)
IR::F32 RoundResultToHalf(IR::IREmitter& ir, const IR::F32& value, bool ftz) {
    const IR::F32 rounded = RoundToHalf(ir, value);
    if (!ftz) {
        return rounded;
    }
    const IR::U32 sign{ir.BitwiseAnd(ir.BitCast<IR::U32>(value), ir.Imm32(0x80000000u))};
    return IR::F32{ir.Select(ir.FPLessThan(ir.FPAbs(value), ir.Imm32(0x1p-14f)), ir.BitCast<IR::F32>(sign), rounded)};
}

IR::U32 PackHalves(IR::IREmitter& ir, const IR::F32& low, const IR::F32& high) {
    return ir.PackHalf2x16(ir.CompositeConstruct(low, high));
}

constexpr IR::FpControl exact_control{.no_contraction = true, .rounding = IR::FpRounding::RN,
                                      .fmz_mode = IR::FmzMode::None};

} // Anonymous namespace

Visitor::HalfPair Visitor::Halves(const Operand& operand, uint32_t swizzle) {
    const IR::U32 word = Value(operand);
    HalfPair pair;
    if (swizzle == 1) {
        pair = {ir.BitCast<IR::F32>(word), ir.BitCast<IR::F32>(word)};
    } else {
        const IR::Value unpacked = ir.UnpackHalf2x16(word);
        const IR::F32 low{ir.CompositeExtract(unpacked, 0)};
        const IR::F32 high{ir.CompositeExtract(unpacked, 1)};
        pair = swizzle == 2 ? HalfPair{low, low} : swizzle == 3 ? HalfPair{high, high} : HalfPair{low, high};
    }
    for (IR::F32& value : pair) {
        value = ir.FPAbsNeg(value, operand.abs, operand.neg);
    }
    return pair;
}

Visitor::HalfPair Visitor::HalfA() {
    return Halves(OperandA(), Bits(74, 2));
}

Visitor::HalfPair Visitor::HalfAt32() {
    const Operand operand = SecondInB(Form()) ? OperandB() : OperandC();
    return Halves(operand, operand.kind == Operand::Kind::Imm ? 0 : Bits(60, 2));
}

Visitor::HalfPair Visitor::HalfAt64() {
    Operand operand;
    operand.kind = Operand::Kind::Reg;
    operand.reg = VReg(64);
    operand.abs = Bit(83);
    operand.neg = Bit(84);
    return Halves(operand, Bits(81, 2));
}

void Visitor::HalfAddMultiply(bool multiply) {
    // HADD2 / HMUL2 Rd, Ra, Sb: a sum or product per half lane, rounded to half (ties to even).
    // Bits: 76 HMUL2 .FMZ, 77 .SAT, 78-79 the result (0 a half pair, 1 .F32), 80 .FTZ. The float
    // sum or product of two halves rounded to half is the half result: the product is exact in
    // float, and for the sum float has 24 >= 2 * 11 + 2 significant bits, so rounding twice gives
    // the same value.
    Require(Bits(81, 11) == 0 && !Bit(76) && !Bit(79), "HADD2/HMUL2 mode");
    const bool ftz = Bit(80);
    if (Bit(78)) {
        // HADD2.F32 Rd, -RZ, Rb.H0_H0: a half of B converted to float (-0 + x is x for every x)
        Require(!multiply && VReg(24) == IR::Reg::RZ && Bit(72) && !Bit(73) && !Bit(77) && !ftz,
                "HADD2 float result");
        const uint32_t swizzle = Bits(60, 2);
        Require(swizzle == 2 || swizzle == 3, "HADD2 float result swizzle");
        F(Dst(), HalfAt32()[0]);
        return;
    }
    const HalfPair a = HalfA();
    const HalfPair b = HalfAt32();
    HalfPair result;
    for (size_t lane = 0; lane < 2; ++lane) {
        IR::F32 x = ftz ? FlushHalfDenormal(ir, a[lane]) : a[lane];
        IR::F32 y = ftz ? FlushHalfDenormal(ir, b[lane]) : b[lane];
        IR::F32 value = RoundResultToHalf(ir, multiply ? ir.FPMul(x, y, exact_control) : ir.FPAdd(x, y, exact_control), ftz);
        if (Bit(77)) {
            value = ir.FPSaturate(value);
        }
        result[lane] = value;
    }
    X(Dst(), PackHalves(ir, result[0], result[1]));
}

void Visitor::HADD2() {
    HalfAddMultiply(false);
}

void Visitor::HMUL2() {
    HalfAddMultiply(true);
}

void Visitor::HFMA2() {
    // HFMA2 Rd, Ra, Sb, Sc: a * b + c per half lane with one rounding to half. B is at bits 32-63
    // and C the register at 64, or the other way around in forms 2 and 3. Bits: 76 .FMZ, 77 .SAT,
    // 78 a float result, 79 .RELU, 80 .FTZ, 86 the B swizzle H0_NH1. The product of two halves is
    // exact in float; the sum is rounded to odd (an inexact float sum gets an odd last bit), which
    // then rounds to half as the exact sum would, since float has 24 >= 11 + 2 bits.
    Require((insn.words[2] & 0x0fe0d000u) == 0, "HFMA2 mode"); // 76, 78-79, 85-91
    const bool ftz = Bit(80);
    const bool b_at_32 = SecondInB(Form());
    const HalfPair a = HalfA();
    const HalfPair b = b_at_32 ? HalfAt32() : HalfAt64();
    const HalfPair c = b_at_32 ? HalfAt64() : HalfAt32();
    Require(Bits(74, 2) != 1 && Bits(b_at_32 ? 60 : 81, 2) != 1, "HFMA2 float factor");
    const auto sub = [&](const IR::F32& lhs, const IR::F32& rhs) {
        return IR::F32{ir.FPAdd(lhs, ir.FPNeg(rhs), exact_control)};
    };
    HalfPair result;
    for (size_t lane = 0; lane < 2; ++lane) {
        const IR::F32 x = ftz ? FlushHalfDenormal(ir, a[lane]) : a[lane];
        const IR::F32 y = ftz ? FlushHalfDenormal(ir, b[lane]) : b[lane];
        const IR::F32 z = ftz ? FlushHalfDenormal(ir, c[lane]) : c[lane];
        const IR::F32 product = ir.FPMul(x, y, exact_control);
        const IR::F32 sum = ir.FPAdd(product, z, exact_control);
        // The rounding error of the sum (Knuth's two-sum), zero when it is exact or not finite
        const IR::F32 z_part = sub(sum, product);
        const IR::F32 error = ir.FPAdd(sub(product, sub(sum, z_part)), sub(z, z_part), exact_control);
        const IR::U32 sum_bits = ir.BitCast<IR::U32>(sum);
        const IR::U1 inexact = ir.LogicalAnd(ir.FPNotEqual(error, ir.Imm32(0.0f), {}, true),
                                             ir.IEqual(ir.BitwiseAnd(sum_bits, ir.Imm32(1)), ir.Imm32(0)));
        // Away from zero when the error has the sign of the sum, else toward zero
        const IR::U1 away = ir.IEqual(ir.BitwiseAnd(ir.BitwiseXor(sum_bits, ir.BitCast<IR::U32>(error)),
                                                    ir.Imm32(0x80000000u)),
                                      ir.Imm32(0));
        const IR::U32 odd_bits{ir.Select(away, ir.IAdd(sum_bits, ir.Imm32(1)), ir.ISub(sum_bits, ir.Imm32(1)))};
        const IR::F32 odd_sum = ir.BitCast<IR::F32>(IR::U32{ir.Select(inexact, odd_bits, sum_bits)});
        IR::F32 value = RoundResultToHalf(ir, odd_sum, ftz);
        if (Bit(77)) {
            value = ir.FPSaturate(value);
        }
        result[lane] = value;
    }
    X(Dst(), PackHalves(ir, result[0], result[1]));
}

void Visitor::HMNMX2() {
    // HMNMX2 Rd, Ra, Sb, Pp: the minimum per half lane where the predicate (87-89, negated by 90)
    // holds, else the maximum
    Require(Bits(76, 11) == 0, "HMNMX2 mode");
    const HalfPair a = HalfA();
    const HalfPair b = HalfAt32();
    const PredOperand min_pred = PredAt(87, 90);
    HalfPair result;
    for (size_t lane = 0; lane < 2; ++lane) {
        if (min_pred.index == 7) {
            result[lane] = min_pred.negated ? ir.FPMax(a[lane], b[lane]) : ir.FPMin(a[lane], b[lane]);
        } else {
            result[lane] = IR::F32{ir.Select(Pred(min_pred), ir.FPMin(a[lane], b[lane]), ir.FPMax(a[lane], b[lane]))};
        }
    }
    X(Dst(), PackHalves(ir, result[0], result[1]));
}

void Visitor::HSETP2() {
    // HSETP2 Pp, Pq, Ra, Sb, Pc: compares the low lanes into P and the high lanes into Q, each
    // combined with the predicate C. Bits: 64-68 none, 69-70 the combining operation, 71 .H_AND,
    // 76-79 the comparison, 80 .FTZ, 81-83 P, 84-86 Q, 87-90 C.
    Require(Bits(64, 5) == 0 && Bits(69, 2) != 3 && !Bit(71), "HSETP2 mode");
    const bool ftz = Bit(80);
    const HalfPair a = HalfA();
    const HalfPair b = HalfAt32();
    const auto compare = static_cast<FPCompareOp>(Bits(76, 4));
    const auto bop = static_cast<BooleanOp>(Bits(69, 2));
    const IR::U1 pred = Pred(PredAt(87, 90));
    const IR::FpControl control{.no_contraction = false, .rounding = IR::FpRounding::DontCare,
                                .fmz_mode = IR::FmzMode::None};
    for (size_t lane = 0; lane < 2; ++lane) {
        const IR::F32 x = ftz ? FlushHalfDenormal(ir, a[lane]) : a[lane];
        const IR::F32 y = ftz ? FlushHalfDenormal(ir, b[lane]) : b[lane];
        const IR::U1 cmp = Maxwell::FloatingPointCompare(ir, x, y, compare, control);
        SetPred(lane == 0 ? 81 : 84, Maxwell::PredicateCombine(ir, cmp, pred, bop));
    }
}

void Visitor::HMMA() {
    // HMMA.1688.F16 / HMMA.16816.F16 Rd, Ra, Rb, Rc: D = A * B + C for the whole warp, with A 16xK,
    // B Kx8 and C, D 16x8 half matrices (PTX mma.sync m16n8k8 / m16n8k16 .f16). Bit 75 selects
    // K = 16; bit 76, a float accumulator, is not done. Lane 4 g + t holds, as half pairs:
    //   A: rows g (Ra, Ra+2) and g + 8 (Ra+1, Ra+3), columns 2 t, 2 t + 1 (and + 8 in Ra+2, Ra+3)
    //   B: column g, rows 2 t, 2 t + 1 (Rb) and 2 t + 8, 2 t + 9 (Rb+1)
    //   C, D: rows g (Rc) and g + 8 (Rc+1), columns 2 t, 2 t + 1
    // On the tensor cores, K = 16 is two K = 8 steps whose result is rounded to half in between.
    // A step adds its 8 exact products to the accumulator, aligned to the largest exponent and
    // truncated below 24 bits (RTX bench, 12,288 outputs), then rounds to half. Here a step sums in
    // float instead (the products of halves are exact in float), which differs in rare near ties.
    Require(Ampere::Guard(insn).IsAlways(), "HMMA under a predicate");
    Require(insn.words[1] >> 8 == 0 && (insn.words[2] & ~0x8ffu) == 0 && (insn.words[3] & 0x1ffu) == 0,
            "HMMA mode");
    const bool k16 = Bit(75);
    const IR::Reg a = VReg(24);
    const IR::Reg b = VReg(32);
    const IR::Reg c = VReg(64);
    Require(a != IR::Reg::RZ && b != IR::Reg::RZ, "HMMA zero register operand");
    const IR::U32 lane = ir.LaneId();
    const IR::U32 group_lane = ir.BitwiseAnd(lane, ir.Imm32(~3u)); // 4 g
    const IR::U32 t = ir.BitwiseAnd(lane, ir.Imm32(3u));
    const auto shuffle = [&](IR::Reg reg, const IR::U32& source) {
        return ir.ShuffleIndex(X(reg), source, ir.Imm32(31), ir.Imm32(0));
    };
    const auto unpack = [&](const IR::U32& word) {
        const IR::Value pair = ir.UnpackHalf2x16(word);
        return std::array<IR::F32, 2>{IR::F32{ir.CompositeExtract(pair, 0)},
                                      IR::F32{ir.CompositeExtract(pair, 1)}};
    };
    // The rows of A this lane needs (g and g + 8) come from lanes 4 g .. 4 g + 3, and its columns
    // of B (2 t and 2 t + 1) from lanes 8 t .. 8 t + 7.
    std::array<std::array<IR::F32, 16>, 2> a_rows;
    std::array<std::array<IR::F32, 16>, 2> b_columns;
    const uint32_t a_regs = k16 ? 4 : 2;
    const uint32_t b_regs = k16 ? 2 : 1;
    for (uint32_t j = 0; j < 4; ++j) {
        const IR::U32 a_source = ir.IAdd(group_lane, ir.Imm32(j));
        for (uint32_t q = 0; q < a_regs; ++q) {
            const auto [low, high] = unpack(shuffle(Next(a, static_cast<int>(q)), a_source));
            const uint32_t k = 2 * j + (q >= 2 ? 8 : 0);
            a_rows[q & 1][k] = low;
            a_rows[q & 1][k + 1] = high;
        }
        for (uint32_t column = 0; column < 2; ++column) {
            const IR::U32 b_source = ir.IAdd(ir.ShiftLeftLogical(t, ir.Imm32(3)), ir.Imm32(4 * column + j));
            for (uint32_t q = 0; q < b_regs; ++q) {
                const auto [low, high] = unpack(shuffle(Next(b, static_cast<int>(q)), b_source));
                b_columns[column][2 * j + 8 * q] = low;
                b_columns[column][2 * j + 8 * q + 1] = high;
            }
        }
    }
    const IR::FpControl control{.no_contraction = false, .rounding = IR::FpRounding::RN,
                                .fmz_mode = IR::FmzMode::DontCare};
    std::array<IR::U32, 2> result;
    for (uint32_t row = 0; row < 2; ++row) {
        const IR::U32 c_word = c == IR::Reg::RZ ? ir.Imm32(0) : X(Next(c, static_cast<int>(row)));
        std::array<IR::F32, 2> sums = unpack(c_word);
        for (uint32_t step = 0; step < (k16 ? 2u : 1u); ++step) {
            for (uint32_t column = 0; column < 2; ++column) {
                if (step != 0) {
                    sums[column] = RoundToHalf(ir, sums[column]); // rounded to half between the steps
                }
                for (uint32_t k = 8 * step; k < 8 * step + 8; ++k) {
                    sums[column] = IR::F32{ir.FPFma(a_rows[row][k], b_columns[column][k], sums[column], control)};
                }
            }
        }
        result[row] = ir.PackHalf2x16(ir.CompositeConstruct(sums[0], sums[1]));
    }
    const IR::Reg d = Dst();
    X(d, result[0]);
    X(Next(d), result[1]);
}

void Visitor::MOVM() {
    // MOVM.16.MT88 Rd, Ra: transposes an 8x8 matrix of 16-bit values held by the warp (PTX
    // movmatrix.m8n8.trans.b16). Lane 4 r + q holds row r, columns 2 q (low half) and 2 q + 1, so
    // its result is column r in rows 2 q and 2 q + 1: half r % 2 of lanes 8 q + r / 2 and + 4.
    Require(Ampere::Guard(insn).IsAlways(), "MOVM under a predicate");
    Require(insn.words[1] == 0 && insn.words[2] == 0, "MOVM mode");
    const IR::U32 source = X(VReg(24));
    const IR::U32 lane = ir.LaneId();
    const IR::U32 low_lane = ir.IAdd(ir.ShiftLeftLogical(ir.BitwiseAnd(lane, ir.Imm32(3)), ir.Imm32(3)),
                                     ir.ShiftRightLogical(lane, ir.Imm32(3)));
    const IR::U32 high_lane = ir.IAdd(low_lane, ir.Imm32(4));
    const IR::U32 shift = ir.BitwiseAnd(ir.ShiftLeftLogical(lane, ir.Imm32(2)), ir.Imm32(16)); // 16 (r % 2)
    const IR::U32 low = ir.BitFieldExtract(ir.ShuffleIndex(source, low_lane, ir.Imm32(31), ir.Imm32(0)), shift, ir.Imm32(16));
    const IR::U32 high = ir.BitFieldExtract(ir.ShuffleIndex(source, high_lane, ir.Imm32(31), ir.Imm32(0)), shift, ir.Imm32(16));
    X(Dst(), ir.BitFieldInsert(low, high, ir.Imm32(16), ir.Imm32(16)));
}

void Visitor::FSWZADD() {
    // Per lane of a quad (operations at bits 32-39, two bits each, lane 0 in the highest):
    // 0: a + b, 1: a - b, 2: b - a, 3: b. nvdisasm prints PP, PN, NP, ZP
    Require(Bits(77, 1) == 0, "FSWZADD .NDV");
    const IR::F32 a = F(VReg(24));
    const IR::F32 b = F(VReg(64));
    const uint32_t ops = Bits(32, 8);
    // The IR's swizzle takes 2-bit selectors in lane order, 0: a + b, 1: -a + b, 2: a - b, 3: b
    uint32_t swizzle = 0;
    for (uint32_t lane = 0; lane < 4; ++lane) {
        const uint32_t op = (ops >> ((3 - lane) * 2)) & 3;
        static constexpr uint32_t map[4]{0, 2, 1, 3};
        swizzle |= map[op] << (lane * 2);
    }
    const IR::FpControl control{.no_contraction = true, .rounding = Rounding(78), .fmz_mode = Bit(80) ? IR::FmzMode::FTZ : IR::FmzMode::None};
    F(Dst(), ir.FSwizzleAdd(a, b, ir.Imm32(swizzle), control));
}

} // namespace Shader::Ampere
