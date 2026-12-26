// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/common_funcs.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
void FCMP(TranslatorVisitor& v, uint64_t insn, const IR::U32& src_a, const IR::F32& operand) {
    union {
        uint64_t insn;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<47, 1, uint64_t> ftz;
        BitField<48, 4, FPCompareOp> compare_op;
    } const fcmp{insn};

    const IR::F32 zero{v.ir.Imm32(0.0f)};
    const IR::FpControl control{.fmz_mode = (fcmp.ftz != 0 ? IR::FmzMode::FTZ : IR::FmzMode::None)};
    const IR::U1 cmp_result{FloatingPointCompare(v.ir, operand, zero, fcmp.compare_op, control)};
    const IR::U32 src_reg{v.X(fcmp.src_reg)};
    const IR::U32 result{v.ir.Select(cmp_result, src_reg, src_a)};

    v.X(fcmp.dest_reg, result);
}
} // Anonymous namespace

void TranslatorVisitor::FCMP_reg(uint64_t insn) {
    FCMP(*this, insn, GetReg20(insn), GetFloatReg39(insn));
}

void TranslatorVisitor::FCMP_rc(uint64_t insn) {
    FCMP(*this, insn, GetReg39(insn), GetFloatCbuf(insn));
}

void TranslatorVisitor::FCMP_cr(uint64_t insn) {
    FCMP(*this, insn, GetCbuf(insn), GetFloatReg39(insn));
}

void TranslatorVisitor::FCMP_imm(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<20, 19, uint64_t> value;
        BitField<56, 1, uint64_t> is_negative;
    } const fcmp{insn};
    const uint32_t sign_bit{fcmp.is_negative != 0 ? (1U << 31) : 0};
    const uint32_t value{static_cast<uint32_t>(fcmp.value) << 12};

    FCMP(*this, insn, ir.Imm32(value | sign_bit), GetFloatReg39(insn));
}

} // namespace Shader::Maxwell
