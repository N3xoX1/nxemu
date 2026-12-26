// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {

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

    if (imul.is_a_signed) {
        const IR::U32 sign{ir.ShiftRightArithmetic(a, ir.Imm32(31))};
        result = ir.ISub(result, ir.BitwiseAnd(sign, b));
    }
    if (imul.is_b_signed) {
        const IR::U32 sign{ir.ShiftRightArithmetic(b, ir.Imm32(31))};
        result = ir.ISub(result, ir.BitwiseAnd(sign, a));
    }
    X(imul.dest_reg, result);
}

} // namespace Shader::Maxwell
