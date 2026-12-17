// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_common/bit_field.h"
#include "yuzu_common/common_types.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
void BFE(TranslatorVisitor& v, u64 insn, const IR::U32& src) {
    union {
        u64 insn;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> offset_reg;
        BitField<40, 1, u64> brev;
        BitField<47, 1, u64> cc;
        BitField<48, 1, u64> is_signed;
    } const bfe{insn};

    const IR::U32 offset{v.ir.BitFieldExtract(src, v.ir.Imm32(0), v.ir.Imm32(8), false)};
    const IR::U32 count{v.ir.BitFieldExtract(src, v.ir.Imm32(8), v.ir.Imm32(8), false)};

    IR::U32 base{v.X(bfe.offset_reg)};
    if (bfe.brev != 0) {
        base = v.ir.BitReverse(base);
    }
    // A SPIR-V extract is poison once the field passes bit 31, where the hardware reads copies of
    // bit 31 when signed and zeros when not; cutting the field at bit 31 gives the same bits.
    const bool is_signed{bfe.is_signed != 0};
    const IR::U32 last_position{v.ir.Imm32(is_signed ? 31 : 32)};
    const IR::U32 position{
        v.ir.Select(v.ir.IGreaterThan(offset, last_position, false), last_position, offset)};
    const IR::U32 room{v.ir.ISub(v.ir.Imm32(32), position)};
    const IR::U32 width{v.ir.Select(v.ir.IGreaterThan(count, room, false), room, count)};
    const IR::U32 result{v.ir.BitFieldExtract(base, position, width, is_signed)};

    v.X(bfe.dest_reg, result);

    if (bfe.cc != 0) {
        const IR::U32 zero{v.ir.Imm32(0)};
        v.SetZFlag(v.ir.IEqual(result, zero));
        v.SetSFlag(v.ir.ILessThan(result, zero, true));
        v.ResetCFlag();
        v.ResetOFlag();
    }
}
} // Anonymous namespace

void TranslatorVisitor::BFE_reg(u64 insn) {
    BFE(*this, insn, GetReg20(insn));
}

void TranslatorVisitor::BFE_cbuf(u64 insn) {
    BFE(*this, insn, GetCbuf(insn));
}

void TranslatorVisitor::BFE_imm(u64 insn) {
    BFE(*this, insn, GetImm20(insn));
}

} // namespace Shader::Maxwell
