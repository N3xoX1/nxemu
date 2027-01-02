// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
[[nodiscard]] IR::U32 MulHigh(IR::IREmitter& ir, const IR::U32& a, const IR::U32& b,
                              bool is_a_signed, bool is_b_signed) {
    // Form the high product with 16-bit limbs, without requiring host Int64 support.
    const IR::U32 shift{ir.Imm32(16)};
    const IR::U32 mask{ir.Imm32(0xffff)};
    const IR::U32 a_low{ir.BitwiseAnd(a, mask)};
    const IR::U32 a_high{ir.ShiftRightLogical(a, shift)};
    const IR::U32 b_low{ir.BitwiseAnd(b, mask)};
    const IR::U32 b_high{ir.ShiftRightLogical(b, shift)};
    const IR::U32 low_product{ir.IMul(a_low, b_low)};
    const IR::U32 cross_a{
        ir.IAdd(ir.IMul(a_high, b_low), ir.ShiftRightLogical(low_product, shift))};
    const IR::U32 cross_b{ir.IAdd(ir.IMul(a_low, b_high), ir.BitwiseAnd(cross_a, mask))};
    IR::U32 result{ir.IAdd(ir.IMul(a_high, b_high), ir.ShiftRightLogical(cross_a, shift))};
    result = ir.IAdd(result, ir.ShiftRightLogical(cross_b, shift));

    if (is_a_signed) {
        const IR::U32 sign{ir.ShiftRightArithmetic(a, ir.Imm32(31))};
        result = ir.ISub(result, ir.BitwiseAnd(sign, b));
    }
    if (is_b_signed) {
        const IR::U32 sign{ir.ShiftRightArithmetic(b, ir.Imm32(31))};
        result = ir.ISub(result, ir.BitwiseAnd(sign, a));
    }
    return result;
}

void IMUL(TranslatorVisitor& v, uint64_t insn, const IR::U32& b) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<39, 1, uint64_t> high;
        BitField<40, 1, uint64_t> is_a_signed;
        BitField<41, 1, uint64_t> is_b_signed;
        BitField<47, 1, uint64_t> cc;
    } const imul{insn};

    if (imul.cc != 0) {
        throw NotImplementedException("IMUL CC");
    }
    const IR::U32 a{v.X(imul.src_reg)};
    v.X(imul.dest_reg, imul.high != 0 ? MulHigh(v.ir, a, b, imul.is_a_signed != 0,
                                                imul.is_b_signed != 0)
                                      : IR::U32{v.ir.IMul(a, b)});
}

void IMAD(TranslatorVisitor& v, uint64_t insn, const IR::U32& b, IR::U32 c) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg_a;
        BitField<47, 1, uint64_t> cc;
        BitField<48, 1, uint64_t> is_a_signed;
        BitField<49, 1, uint64_t> x;
        BitField<50, 1, uint64_t> sat;
        BitField<51, 1, uint64_t> neg_product;
        BitField<52, 1, uint64_t> neg_c;
        BitField<53, 1, uint64_t> is_b_signed;
        BitField<54, 1, uint64_t> high;
    } const imad{insn};

    if (imad.cc != 0) {
        throw NotImplementedException("IMAD CC");
    }
    if (imad.x != 0) {
        throw NotImplementedException("IMAD X");
    }
    if (imad.sat != 0 && (imad.high == 0 || imad.is_a_signed == 0 || imad.is_b_signed == 0 ||
                          imad.neg_c != 0)) {
        // PTX only has mad.hi.sat.s32
        throw NotImplementedException("IMAD SAT other than HI S32");
    }
    if (imad.neg_product != 0 && imad.neg_c != 0) {
        // IADD uses both bits for "plus one". Nothing confirms what they do here.
        throw NotImplementedException("IMAD with both operands negated");
    }
    if (imad.neg_product != 0 && imad.high != 0) {
        throw NotImplementedException("IMAD HI with a negated product");
    }
    const IR::U32 a{v.X(imad.src_reg_a)};
    IR::U32 product{imad.high != 0 ? MulHigh(v.ir, a, b, imad.is_a_signed != 0,
                                             imad.is_b_signed != 0)
                                   : IR::U32{v.ir.IMul(a, b)}};
    if (imad.neg_product != 0) {
        product = IR::U32{v.ir.INeg(product)};
    }
    if (imad.neg_c != 0) {
        c = IR::U32{v.ir.INeg(c)};
    }
    IR::U32 result{v.ir.IAdd(product, c)};
    if (imad.sat != 0) {
        // The sum overflows when its sign is the opposite of the sign of both operands
        const IR::U32 changed{v.ir.BitwiseAnd(v.ir.BitwiseXor(product, result),
                                              v.ir.BitwiseXor(c, result))};
        const IR::U32 limit{v.ir.BitwiseXor(v.ir.ShiftRightArithmetic(c, v.ir.Imm32(31)),
                                            v.ir.Imm32(0x7fffffff))};
        result = IR::U32{v.ir.Select(v.ir.ILessThan(changed, v.ir.Imm32(0), true), limit, result)};
    }
    v.X(imad.dest_reg, result);
}
} // Anonymous namespace

void TranslatorVisitor::IMUL32I(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<52, 1, uint64_t> cc;
        BitField<53, 1, uint64_t> high;
        BitField<54, 1, uint64_t> is_a_signed;
        BitField<55, 1, uint64_t> is_b_signed;
    } const imul{insn};

    if (imul.cc) {
        throw NotImplementedException("IMUL32I CC");
    }

    const IR::U32 a{X(imul.src_reg)};
    const IR::U32 b{GetImm32(insn)};
    if (!imul.high) {
        X(imul.dest_reg, ir.IMul(a, b));
        return;
    }

    X(imul.dest_reg, MulHigh(ir, a, b, imul.is_a_signed != 0, imul.is_b_signed != 0));
}

void TranslatorVisitor::IMUL_reg(uint64_t insn) {
    IMUL(*this, insn, GetReg20(insn));
}

void TranslatorVisitor::IMUL_cbuf(uint64_t insn) {
    IMUL(*this, insn, GetCbuf(insn));
}

void TranslatorVisitor::IMUL_imm(uint64_t insn) {
    IMUL(*this, insn, GetImm20(insn));
}

void TranslatorVisitor::IMAD_reg(uint64_t insn) {
    IMAD(*this, insn, GetReg20(insn), GetReg39(insn));
}

void TranslatorVisitor::IMAD_rc(uint64_t insn) {
    IMAD(*this, insn, GetReg39(insn), GetCbuf(insn));
}

void TranslatorVisitor::IMAD_cr(uint64_t insn) {
    IMAD(*this, insn, GetCbuf(insn), GetReg39(insn));
}

void TranslatorVisitor::IMAD_imm(uint64_t insn) {
    IMAD(*this, insn, GetImm20(insn), GetReg39(insn));
}

} // namespace Shader::Maxwell
