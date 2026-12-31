// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <numbers>
#include <optional>

#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"

namespace Shader::Ampere {
namespace {

using Maxwell::BooleanOp;
using Maxwell::FPCompareOp;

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

void Visitor::HADD2() {
    // HADD2.F32 Rd, -RZ, Rb.H0_H0: a half of B (selected by bits 60-61) converted to float
    Require(Bit(78), "HADD2 packed result");
    Require(Bits(24, 8) == 0xff, "HADD2 with a first operand");
    Require(!Bit(77), "HADD2 saturation");
    const IR::Value halves = ir.UnpackHalf2x16(B());
    const uint32_t swizzle = Bits(60, 2);
    Require(swizzle == 2 || swizzle == 3, "HADD2 swizzle");
    IR::F32 value{ir.CompositeExtract(halves, swizzle == 2 ? 0 : 1)};
    value = ir.FPAbsNeg(value, Bit(62), Bit(63));
    F(Dst(), value);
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
