// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
void SHR(TranslatorVisitor& v, uint64_t insn, const IR::U32& shift) {
    union {
        uint64_t insn;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg_a;
        BitField<39, 1, uint64_t> is_wrapped;
        BitField<40, 1, uint64_t> brev;
        BitField<43, 1, uint64_t> xmode;
        BitField<47, 1, uint64_t> cc;
        BitField<48, 1, uint64_t> is_signed;
    } const shr{insn};

    if (shr.xmode != 0) {
        throw NotImplementedException("SHR.XMODE");
    }
    if (shr.cc != 0) {
        throw NotImplementedException("SHR.CC");
    }

    IR::U32 base{v.X(shr.src_reg_a)};
    if (shr.brev == 1) {
        base = v.ir.BitReverse(base);
    }
    IR::U32 result;
    if (shr.is_wrapped != 0) {
        const IR::U32 wrapped_shift{v.ir.BitwiseAnd(shift, v.ir.Imm32(31))};
        result = IR::U32{shr.is_signed != 0 ? v.ir.ShiftRightArithmetic(base, wrapped_shift)
                                            : v.ir.ShiftRightLogical(base, wrapped_shift)};
    } else if (shr.is_signed != 0) {
        // SPIR-V leaves shifts of 32 or more undefined; a shift of 31 already fills every bit
        // with the sign.
        result = IR::U32{v.ir.ShiftRightArithmetic(base, v.ir.UMin(shift, v.ir.Imm32(31)))};
    } else {
        const IR::U1 in_range{v.ir.ILessThan(shift, v.ir.Imm32(32), false)};
        result = IR::U32{v.ir.Select(in_range, v.ir.ShiftRightLogical(base, shift), v.ir.Imm32(0))};
    }
    v.X(shr.dest_reg, result);
}
} // Anonymous namespace

void TranslatorVisitor::SHR_reg(uint64_t insn) {
    SHR(*this, insn, GetReg20(insn));
}

void TranslatorVisitor::SHR_cbuf(uint64_t insn) {
    SHR(*this, insn, GetCbuf(insn));
}

void TranslatorVisitor::SHR_imm(uint64_t insn) {
    SHR(*this, insn, GetImm20(insn));
}
} // namespace Shader::Maxwell
