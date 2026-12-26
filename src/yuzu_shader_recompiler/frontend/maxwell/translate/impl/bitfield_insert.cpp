// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
void BFI(TranslatorVisitor& v, uint64_t insn, const IR::U32& src_a, const IR::U32& base) {
    union {
        uint64_t insn;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> insert_reg;
        BitField<47, 1, uint64_t> cc;
    } const bfi{insn};

    const IR::U32 zero{v.ir.Imm32(0)};
    const IR::U32 offset{v.ir.BitFieldExtract(src_a, zero, v.ir.Imm32(8), false)};
    const IR::U32 count{v.ir.BitFieldExtract(src_a, v.ir.Imm32(8), v.ir.Imm32(8), false)};

    // A SPIR-V insert is poison once the field passes bit 31, where the hardware drops the bits
    // that do not fit; cutting the field at bit 31 gives the same result.
    const IR::U32 word_size{v.ir.Imm32(32)};
    const IR::U32 position{
        v.ir.Select(v.ir.IGreaterThan(offset, word_size, false), word_size, offset)};
    const IR::U32 room{v.ir.ISub(word_size, position)};
    const IR::U32 width{v.ir.Select(v.ir.IGreaterThan(count, room, false), room, count)};
    const IR::U32 insert{v.X(bfi.insert_reg)};
    const IR::U32 result{v.ir.BitFieldInsert(base, insert, position, width)};

    v.X(bfi.dest_reg, result);
    if (bfi.cc != 0) {
        v.SetZFlag(v.ir.IEqual(result, zero));
        v.SetSFlag(v.ir.ILessThan(result, zero, true));
        v.ResetCFlag();
        v.ResetOFlag();
    }
}
} // Anonymous namespace

void TranslatorVisitor::BFI_reg(uint64_t insn) {
    BFI(*this, insn, GetReg20(insn), GetReg39(insn));
}

void TranslatorVisitor::BFI_rc(uint64_t insn) {
    BFI(*this, insn, GetReg39(insn), GetCbuf(insn));
}

void TranslatorVisitor::BFI_cr(uint64_t insn) {
    BFI(*this, insn, GetCbuf(insn), GetReg39(insn));
}

void TranslatorVisitor::BFI_imm(uint64_t insn) {
    BFI(*this, insn, GetImm20(insn), GetReg39(insn));
}

} // namespace Shader::Maxwell
