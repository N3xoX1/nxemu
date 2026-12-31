// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>

#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"

namespace Shader::Ampere {
namespace {

using Maxwell::BooleanOp;
using Maxwell::CompareOp;

/// An integer operand with its negate bit: two's complement negation, or (in .X forms) NOT
IR::U32 Negated(IR::IREmitter& ir, const IR::U32& value, bool neg, bool bitwise) {
    if (!neg) {
        return value;
    }
    return bitwise ? ir.BitwiseNot(value) : IR::U32{ir.INeg(value)};
}

IR::U64 Zext(IR::IREmitter& ir, const IR::U32& value) {
    return IR::U64{ir.UConvert(64, value)};
}

/// High word of the 64-bit product of two words, from 16-bit partial products
IR::U32 MulHigh(IR::IREmitter& ir, const IR::U32& a, const IR::U32& b, bool is_signed) {
    const IR::U32 mask = ir.Imm32(0xffff);
    const IR::U32 sixteen = ir.Imm32(16);
    const IR::U32 a0 = ir.BitwiseAnd(a, mask);
    const IR::U32 a1 = IR::U32{ir.ShiftRightLogical(a, sixteen)};
    const IR::U32 b0 = ir.BitwiseAnd(b, mask);
    const IR::U32 b1 = IR::U32{ir.ShiftRightLogical(b, sixteen)};
    const IR::U32 p00 = ir.IMul(a0, b0);
    const IR::U32 p01 = ir.IMul(a0, b1);
    const IR::U32 p10 = ir.IMul(a1, b0);
    const IR::U32 p11 = ir.IMul(a1, b1);
    // Bits 16-47 of the product, whose carry into bit 32 goes to the high word
    const IR::U32 middle = IR::U32{ir.IAdd(ir.IAdd(IR::U32{ir.ShiftRightLogical(p00, sixteen)}, ir.BitwiseAnd(p01, mask)),
                                           ir.BitwiseAnd(p10, mask))};
    IR::U32 high = IR::U32{ir.IAdd(ir.IAdd(p11, IR::U32{ir.ShiftRightLogical(p01, sixteen)}),
                                   ir.IAdd(IR::U32{ir.ShiftRightLogical(p10, sixteen)},
                                           IR::U32{ir.ShiftRightLogical(middle, sixteen)}))};
    if (is_signed) {
        // As two's complement: subtract b when a is negative and a when b is negative
        const IR::U32 a_sign = IR::U32{ir.ShiftRightArithmetic(a, ir.Imm32(31))};
        const IR::U32 b_sign = IR::U32{ir.ShiftRightArithmetic(b, ir.Imm32(31))};
        high = IR::U32{ir.ISub(high, ir.BitwiseAnd(a_sign, b))};
        high = IR::U32{ir.ISub(high, ir.BitwiseAnd(b_sign, a))};
    }
    return high;
}

/// Carry out bits 32 and 33 of a sum of up to three words, negated ones counting as ~x + 1
IR::U64 WideSum(IR::IREmitter& ir, const std::array<IR::U32, 3>& values, const std::array<bool, 3>& neg,
                bool bitwise, const IR::U32& carry) {
    IR::U64 sum = Zext(ir, carry);
    for (size_t i = 0; i < 3; ++i) {
        if (neg[i] && !bitwise) {
            sum = ir.IAdd(sum, ir.IAdd(Zext(ir, ir.BitwiseNot(values[i])), ir.Imm64(uint64_t{1})));
        } else {
            sum = ir.IAdd(sum, Zext(ir, neg[i] ? ir.BitwiseNot(values[i]) : values[i]));
        }
    }
    return sum;
}

IR::U32 HighWord(IR::IREmitter& ir, const IR::U64& value) {
    return IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(value), 1)};
}

IR::U32 BoolToU32(IR::IREmitter& ir, const IR::U1& value) {
    return IR::U32{ir.Select(value, ir.Imm32(1), ir.Imm32(0))};
}

IR::U32 BoolMask(IR::IREmitter& ir, const IR::U1& value) {
    return IR::U32{ir.Select(value, ir.Imm32(0xffffffffu), ir.Imm32(0))};
}

} // Anonymous namespace

void Visitor::MOV() {
    // B is the source; bits 72-75 the quad lanes written (all of them in every program seen)
    if (Opcode() != 0x882 && Opcode() != 0xc82) {
        Require(Bits(72, 4) == 0xf, "MOV quad lanes");
    }
    X(Dst(), B());
}

void Visitor::SEL() {
    const IR::U32 a = A();
    const IR::U32 b = B();
    X(Dst(), IR::U32{ir.Select(Pred(PredAt(87, 90)), a, b)});
}

void Visitor::IADD3() {
    // A + B + C. Bit 74 (.X) adds the carries at 87-90 and 77-80, and makes the negate bits
    // bitwise NOT; carry outs (overflow past bit 32 and past bit 33) at 81-83 and 84-86.
    const Operand oa = OperandA(), ob = OperandB(), oc = OperandC();
    const bool extended = Bit(74);
    const IR::U32 a = Value(oa), b = Value(ob), c = Value(oc);
    IR::U32 sum = ir.IAdd(ir.IAdd(Negated(ir, a, oa.neg, extended), Negated(ir, b, ob.neg, extended)),
                          Negated(ir, c, oc.neg, extended));
    IR::U32 carry_in = ir.Imm32(0);
    if (extended) {
        const IR::U32 carry0 = BoolToU32(ir, Pred(PredAt(87, 90)));
        const IR::U32 carry1 = BoolToU32(ir, Pred(PredAt(77, 80)));
        carry_in = ir.IAdd(carry0, carry1);
        sum = ir.IAdd(sum, carry_in);
    }
    X(Dst(), sum);
    if (Bits(81, 3) != 7 || Bits(84, 3) != 7) {
        const IR::U64 wide = WideSum(ir, {a, b, c}, {oa.neg, ob.neg, oc.neg}, extended, carry_in);
        const IR::U32 high = HighWord(ir, wide);
        SetPred(81, ir.INotEqual(high, ir.Imm32(0)));
        SetPred(84, ir.IGreaterThanEqual(high, ir.Imm32(2), false));
    }
}

void Visitor::IMAD() {
    // Low word of A * B + C. Bit 74 (.X) adds the carry at 87-90, and its negate bit on C is a
    // bitwise NOT, as for IADD3.
    const Operand oa = OperandA(), ob = OperandB(), oc = OperandC();
    const bool extended = Bit(74);
    Require(Bits(81, 3) == 7, "IMAD carry out");
    IR::U32 product = ir.IMul(Value(oa), Value(ob));
    if (oa.neg != ob.neg) {
        product = IR::U32{ir.INeg(product)};
    }
    IR::U32 result = IR::U32{ir.IAdd(product, Negated(ir, Value(oc), oc.neg, extended))};
    if (extended) {
        result = IR::U32{ir.IAdd(result, BoolToU32(ir, Pred(PredAt(87, 90))))};
    }
    X(Dst(), result);
}

namespace {
/// A * B + C as two 32-bit words. C is a register pair when a register, otherwise a word extended
/// as the operation's sign says. Word math keeps the low word's additions visible to pointer
/// tracking.
std::pair<IR::U32, IR::U32> WideMultiplyAdd(Visitor& v, bool is_signed) {
    IR::IREmitter& ir = v.ir;
    const Operand oc = v.OperandC();
    v.Require(!oc.neg, "IMAD wide negated addend");
    const IR::U32 a = v.A();
    const IR::U32 b = v.B();
    IR::U32 c_low;
    IR::U32 c_high;
    if (oc.kind == Operand::Kind::Reg) {
        c_low = v.X(oc.reg);
        c_high = v.X(Visitor::Next(oc.reg));
    } else {
        c_low = v.Value(oc);
        c_high = is_signed ? IR::U32{ir.ShiftRightArithmetic(c_low, ir.Imm32(31))} : ir.Imm32(0);
    }
    const IR::U32 product_low = ir.IMul(a, b);
    const IR::U32 product_high = MulHigh(ir, a, b, is_signed);
    const IR::U32 low = IR::U32{ir.IAdd(product_low, c_low)};
    const IR::U32 carry = BoolToU32(ir, ir.ILessThan(low, product_low, false));
    const IR::U32 high = IR::U32{ir.IAdd(ir.IAdd(product_high, c_high), carry)};
    return {low, high};
}
} // Anonymous namespace

void Visitor::IMAD_HI() {
    // High word of A * B + C:C+1 (bit 73: signed)
    Require(!Bit(74), "IMAD.HI.X");
    Require(Bits(81, 3) == 7, "IMAD.HI carry out");
    X(Dst(), WideMultiplyAdd(*this, Bit(73)).second);
}

void Visitor::IMAD_WIDE() {
    // A * B + C as 64 bits into a register pair (bit 73: signed)
    Require(!Bit(74), "IMAD.WIDE.X");
    Require(Bits(81, 3) == 7, "IMAD.WIDE carry out");
    const auto [low, high] = WideMultiplyAdd(*this, Bit(73));
    const IR::Reg dst = Dst();
    X(dst, low);
    X(Next(dst), high);
}

void Visitor::IMNMX() {
    // Bit 73: signed; the predicate at 87-90 picks the minimum
    const bool is_signed = Bit(73);
    const IR::U32 a = A();
    const IR::U32 b = B();
    const PredOperand min_pred = PredAt(87, 90);
    const IR::U32 min = is_signed ? ir.SMin(a, b) : ir.UMin(a, b);
    const IR::U32 max = is_signed ? ir.SMax(a, b) : ir.UMax(a, b);
    if (min_pred.index == 7) {
        X(Dst(), min_pred.negated ? max : min);
        return;
    }
    X(Dst(), IR::U32{ir.Select(Pred(min_pred), min, max)});
}

void Visitor::IABS() {
    X(Dst(), ir.IAbs(B()));
}

void Visitor::ISETP() {
    // Bits: 72 .EX (a high word compare: equal words take the predicate at 68-71), 73 signed,
    // 74-75 combining operation, 76-78 comparison, 81-83 and 84-86 results, 87-90 combined
    Require(Bits(74, 2) != 3, "ISETP combining operation");
    const IR::U32 a = A();
    const IR::U32 b = B();
    const bool is_signed = Bit(73);
    const auto op = static_cast<CompareOp>(Bits(76, 3));
    IR::U1 cmp = Maxwell::IntegerCompare(ir, a, b, op, is_signed);
    if (Bit(72) && op != CompareOp::False && op != CompareOp::True) {
        cmp = IR::U1{ir.Select(ir.IEqual(a, b), Pred(PredAt(68, 71)), cmp)};
    }
    const auto bop = static_cast<BooleanOp>(Bits(74, 2));
    const IR::U1 pred = Pred(PredAt(87, 90));
    SetPred(81, Maxwell::PredicateCombine(ir, cmp, pred, bop));
    SetPred(84, Maxwell::PredicateCombine(ir, ir.LogicalNot(cmp), pred, bop));
}

void Visitor::LOP3() {
    // Table at 72-79; the predicate at 81-83 is (result != 0) combined with the one at 87-90,
    // by AND when bit 80 (.PAND) is set and by OR otherwise
    const IR::U32 result = Maxwell::ApplyLop3Lut(ir, A(), B(), C(), Bits(72, 8));
    X(Dst(), result);
    if (Bits(81, 3) != 7) {
        const IR::U1 nonzero = ir.INotEqual(result, ir.Imm32(0));
        const IR::U1 pred = Pred(PredAt(87, 90));
        SetPred(81, Bit(80) ? ir.LogicalAnd(nonzero, pred) : ir.LogicalOr(nonzero, pred));
    }
}

void Visitor::SHF() {
    // Funnel shift of C:A (C high) by B. Bits: 73-74 type (0 I64, 1 U64, 2 I32, 3 U32), 75 .W
    // (the amount wraps instead of clamping), 76 right, 80 .HI (the high word of the result)
    const uint32_t type = Bits(73, 2);
    const bool is_signed = type == 0 || type == 2;
    const uint32_t width = type <= 1 ? 64 : 32;
    const bool wrap = Bit(75);
    const bool right = Bit(76);
    const bool high = Bit(80);
    const IR::U32 low_word = A();
    const IR::U32 high_word = C();
    const Operand shift_operand = OperandB();
    if (shift_operand.kind == Operand::Kind::Imm) {
        const uint32_t raw = shift_operand.imm;
        const uint32_t shift = wrap ? (raw & (width - 1)) : std::min(raw, width);
        // 32-bit arithmetic for an immediate amount
        if (shift == 0) {
            X(Dst(), high ? high_word : low_word);
            return;
        }
        if (!right) {
            // x << s: low = A << s; high = C << s | A >> (32 - s)
            if (shift >= 64) {
                X(Dst(), ir.Imm32(0));
            } else if (shift >= 32) {
                X(Dst(), high ? (shift == 32 ? low_word : IR::U32{ir.ShiftLeftLogical(low_word, ir.Imm32(shift - 32))})
                              : ir.Imm32(0));
            } else if (high) {
                X(Dst(), ir.BitwiseOr(ir.ShiftLeftLogical(high_word, ir.Imm32(shift)),
                                      ir.ShiftRightLogical(low_word, ir.Imm32(32 - shift))));
            } else {
                X(Dst(), ir.ShiftLeftLogical(low_word, ir.Imm32(shift)));
            }
            return;
        }
        // x >> s (arithmetic for signed types)
        const auto shift_high = [&](uint32_t amount) -> IR::U32 {
            if (amount >= 32) {
                return is_signed ? IR::U32{ir.ShiftRightArithmetic(high_word, ir.Imm32(31))} : ir.Imm32(0);
            }
            return is_signed ? ir.ShiftRightArithmetic(high_word, ir.Imm32(amount))
                             : ir.ShiftRightLogical(high_word, ir.Imm32(amount));
        };
        if (high) {
            X(Dst(), shift_high(shift));
        } else if (shift >= 32) {
            X(Dst(), shift_high(shift - 32));
        } else {
            X(Dst(), ir.BitwiseOr(ir.ShiftRightLogical(low_word, ir.Imm32(shift)),
                                  ir.ShiftLeftLogical(high_word, ir.Imm32(32 - shift))));
        }
        return;
    }
    // A register amount: 64-bit arithmetic, with the amount clamped below the width
    IR::U32 shift = Value(shift_operand);
    shift = wrap ? ir.BitwiseAnd(shift, ir.Imm32(width - 1)) : ir.UMin(shift, ir.Imm32(width));
    const IR::U64 x{ir.PackUint2x32(ir.CompositeConstruct(low_word, high_word))};
    const IR::U1 full = ir.IGreaterThanEqual(shift, ir.Imm32(64), false);
    const IR::U32 safe_shift = ir.UMin(shift, ir.Imm32(63));
    IR::U64 shifted;
    if (!right) {
        shifted = IR::U64{ir.Select(full, ir.Imm64(uint64_t{0}), ir.ShiftLeftLogical(x, safe_shift))};
    } else if (is_signed) {
        shifted = ir.ShiftRightArithmetic(x, safe_shift); // a shift by 63 already fills with the sign
    } else {
        shifted = IR::U64{ir.Select(full, ir.Imm64(uint64_t{0}), ir.ShiftRightLogical(x, safe_shift))};
    }
    const IR::Value words = ir.UnpackUint2x32(shifted);
    X(Dst(), IR::U32{ir.CompositeExtract(words, high ? 1 : 0)});
}

void Visitor::LEA() {
    // (A << shift) + B, the shift at 75-79. Bit 80 (.HI): (C:A) >> (32 - shift) instead.
    // Bit 72 negates the shifted value (NOT in .X), bit 74 (.X) adds the carry at 87-90.
    // Carry out at 81-83.
    const Operand oa = OperandA(), ob = OperandB();
    const uint32_t shift = Bits(75, 5);
    const bool extended = Bit(74);
    const IR::U32 a = Value(oa);
    IR::U32 shifted;
    if (Bit(80)) {
        const IR::U32 a_high = C();
        shifted = shift == 0 ? a_high
                             : ir.BitwiseOr(ir.ShiftRightLogical(a, ir.Imm32(32 - shift)),
                                            ir.ShiftLeftLogical(a_high, ir.Imm32(shift)));
    } else {
        shifted = ir.ShiftLeftLogical(a, ir.Imm32(shift));
    }
    const IR::U32 b = Value(ob);
    const IR::U32 term_a = Negated(ir, shifted, Bit(72), extended);
    const IR::U32 term_b = Negated(ir, b, ob.neg, extended);
    IR::U32 carry = ir.Imm32(0);
    IR::U32 sum = ir.IAdd(term_a, term_b);
    if (extended) {
        carry = BoolToU32(ir, Pred(PredAt(87, 90)));
        sum = ir.IAdd(sum, carry);
    }
    X(Dst(), sum);
    if (Bits(81, 3) != 7) {
        const IR::U64 wide =
            WideSum(ir, {shifted, b, ir.Imm32(0)}, {Bit(72), ob.neg, false}, extended, carry);
        SetPred(81, ir.INotEqual(HighWord(ir, wide), ir.Imm32(0)));
    }
}

void Visitor::PRMT() {
    // Bytes of C:A (A bytes 0-3, C bytes 4-7) chosen by the selector B, a nibble per result
    // byte; bit 3 of a nibble replicates the chosen byte's sign. Bits 72-74: mode (0 index).
    Require(Bits(72, 3) == 0, "PRMT mode");
    const Operand selector = OperandB();
    Require(selector.kind == Operand::Kind::Imm, "PRMT with a register selector");
    const IR::U32 a = A();
    const IR::U32 c = C();
    IR::U32 result = ir.Imm32(0);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t nibble = (selector.imm >> (i * 4)) & 0xf;
        const uint32_t byte = nibble & 7;
        const IR::U32& source = byte < 4 ? a : c;
        const IR::U32 offset = ir.Imm32((byte & 3) * 8);
        IR::U32 value;
        if (nibble & 8) {
            // The sign bit of the byte, replicated
            value = ir.BitFieldExtract(source, ir.Imm32((byte & 3) * 8 + 7), ir.Imm32(1), true);
            value = ir.BitwiseAnd(value, ir.Imm32(0xff));
        } else {
            value = ir.BitFieldExtract(source, offset, ir.Imm32(8), false);
        }
        result = i == 0 ? value : ir.BitFieldInsert(result, value, ir.Imm32(i * 8), ir.Imm32(8));
    }
    X(Dst(), result);
}

void Visitor::SGXT() {
    // The low B bits of A, sign (bit 73) or zero extended; bit 75 (.W) wraps the width
    const IR::U32 a = A();
    const Operand ob = OperandB();
    const bool is_signed = Bit(73);
    if (ob.kind == Operand::Kind::Imm) {
        const uint32_t bits = Bit(75) ? (ob.imm & 31) : std::min(ob.imm, 32u);
        if (bits >= 32) {
            X(Dst(), a);
        } else if (bits == 0) {
            X(Dst(), ir.Imm32(0));
        } else {
            X(Dst(), ir.BitFieldExtract(a, ir.Imm32(0), ir.Imm32(bits), is_signed));
        }
        return;
    }
    IR::U32 bits = Value(ob);
    bits = Bit(75) ? ir.BitwiseAnd(bits, ir.Imm32(31)) : ir.UMin(bits, ir.Imm32(32));
    const IR::U32 extracted = ir.BitFieldExtract(a, ir.Imm32(0), ir.UMin(bits, ir.Imm32(31)), is_signed);
    const IR::U32 result{ir.Select(ir.IGreaterThanEqual(bits, ir.Imm32(32), false), a,
                                   ir.Select(ir.IEqual(bits, ir.Imm32(0)), ir.Imm32(0), extracted))};
    X(Dst(), result);
}

void Visitor::POPC() {
    // Bit 63 complements the source first
    IR::U32 value = B();
    if (Bit(63) && OperandB().kind != Operand::Kind::Imm) {
        value = ir.BitwiseNot(value);
    }
    X(Dst(), ir.BitCount(value));
}

void Visitor::FLO() {
    // Index of the highest set bit (or, signed, the highest bit unlike the sign), 0xffffffff for
    // none. Bit 73: signed, 74: .SH (the shift amount, 31 - index), 63 complements the source
    IR::U32 value = B();
    if (Bit(63) && OperandB().kind != Operand::Kind::Imm) {
        value = ir.BitwiseNot(value);
    }
    const IR::U32 msb = Bit(73) ? ir.FindSMsb(value) : ir.FindUMsb(value);
    if (Bit(74)) {
        // 31 - index; none found stays 0xffffffff
        const IR::U1 none = ir.IEqual(msb, ir.Imm32(0xffffffffu));
        X(Dst(), IR::U32{ir.Select(none, msb, ir.ISub(ir.Imm32(31), msb))});
        return;
    }
    X(Dst(), msb);
}

void Visitor::BREV() {
    X(Dst(), ir.BitReverse(B()));
}

namespace {

IR::U1 ApplyPredicateLut(IR::IREmitter& ir, const IR::U1& a, const IR::U1& b, const IR::U1& c, uint32_t lut) {
    const IR::U32 result = Maxwell::ApplyLop3Lut(ir, BoolMask(ir, a), BoolMask(ir, b), BoolMask(ir, c), lut);
    return ir.INotEqual(result, ir.Imm32(0));
}

} // Anonymous namespace

void Visitor::PLOP3() {
    // Sources at 87-90, 77-80 and 68-71 (a uniform predicate when bit 67 is set); the tables
    // for the results at 81-83 (bits 64-66 and 72-76) and 84-86 (bits 16-23)
    const IR::U1 a = Pred(VPredAt(87, 90));
    const IR::U1 b = Pred(VPredAt(77, 80));
    const IR::U1 c = Pred(Ampere::PredAt(insn, 68, 71, Bit(67)));
    const uint32_t lut0 = Bits(64, 3) | (Bits(72, 5) << 3);
    const uint32_t lut1 = Bits(16, 8);
    if (Bits(81, 3) != 7) {
        SetPred(81, ApplyPredicateLut(ir, a, b, c, lut0), false);
    }
    if (Bits(84, 3) != 7) {
        SetPred(84, ApplyPredicateLut(ir, a, b, c, lut1), false);
    }
}

void Visitor::UPLOP3() {
    const IR::U1 a = Pred(Ampere::PredAt(insn, 87, 90, true));
    const IR::U1 b = Pred(Ampere::PredAt(insn, 77, 80, true));
    const IR::U1 c = Pred(Ampere::PredAt(insn, 68, 71, true));
    const uint32_t lut0 = Bits(64, 3) | (Bits(72, 5) << 3);
    const uint32_t lut1 = Bits(16, 8);
    if (Bits(81, 3) != 7) {
        SetPred(81, ApplyPredicateLut(ir, a, b, c, lut0), true);
    }
    if (Bits(84, 3) != 7) {
        SetPred(84, ApplyPredicateLut(ir, a, b, c, lut1), true);
    }
}

namespace {

/// P0-P6 (or UP0-UP6) as bits 0-6
IR::U32 PredicateBits(IR::IREmitter& ir, bool uniform) {
    IR::U32 value = ir.Imm32(0);
    for (uint32_t i = 0; i < 7; ++i) {
        const IR::U1 pred = ir.GetPred(PredOperand{i, false, uniform}.Pred());
        value = ir.BitwiseOr(value, IR::U32{ir.Select(pred, ir.Imm32(1u << i), ir.Imm32(0))});
    }
    return value;
}

} // Anonymous namespace

void Visitor::P2R() {
    // Rd = (A & ~mask) | ((P bits << byte) & mask), the mask B shifted to byte 76-77
    const uint32_t shift = Bits(76, 2) * 8;
    const IR::U32 mask = ir.ShiftLeftLogical(B(), ir.Imm32(shift));
    const IR::U32 preds = ir.ShiftLeftLogical(PredicateBits(ir, false), ir.Imm32(shift));
    X(Dst(), ir.BitwiseOr(ir.BitwiseAnd(A(), ir.BitwiseNot(mask)), ir.BitwiseAnd(preds, mask)));
}

void Visitor::UP2UR() {
    // URd = (URa & ~mask) | ((UP bits << byte) & mask)
    const uint32_t shift = Bits(76, 2) * 8;
    const Operand mask_operand = OperandB();
    Require(mask_operand.kind == Operand::Kind::Imm, "UP2UR mask");
    const IR::U32 mask = ir.Imm32(mask_operand.imm << shift);
    const IR::U32 preds = ir.ShiftLeftLogical(PredicateBits(ir, true), ir.Imm32(shift));
    X(Dst(), ir.BitwiseOr(ir.BitwiseAnd(A(), ir.BitwiseNot(mask)), ir.BitwiseAnd(preds, mask)));
}

void Visitor::R2P() {
    // Pi = bit (8 * byte + i) of A, for the bits of the mask B, byte at 76-77
    const Operand mask_operand = OperandB();
    Require(mask_operand.kind == Operand::Kind::Imm, "R2P mask");
    const uint32_t shift = Bits(76, 2) * 8;
    const IR::U32 value = A();
    for (uint32_t i = 0; i < 7; ++i) {
        if ((mask_operand.imm >> i) & 1) {
            const IR::U32 bit = ir.BitwiseAnd(value, ir.Imm32(1u << (shift + i)));
            ir.SetPred(static_cast<IR::Pred>(i), ir.INotEqual(bit, ir.Imm32(0)));
        }
    }
}

} // namespace Shader::Ampere
