// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class PermuteMode : uint64_t {
    IDX,
    F4E,
    B4E,
    RC8,
    ECL,
    ECR,
    RC16,
};

// For the special modes, the two low bits of the selector pick one of four fixed byte orders.
// Each order is written as an IDX selector: one nibble per destination byte, byte 0 in the low nibble.
constexpr std::array<std::array<uint32_t, 4>, 6> MODE_SELECTORS{{
    {0x3210, 0x4321, 0x5432, 0x6543}, // F4E
    {0x5670, 0x6701, 0x7012, 0x0123}, // B4E
    {0x0000, 0x1111, 0x2222, 0x3333}, // RC8
    {0x3210, 0x3211, 0x3222, 0x3333}, // ECL
    {0x0000, 0x1110, 0x2210, 0x3210}, // ECR
    {0x1010, 0x3232, 0x1010, 0x3232}, // RC16
}};

// Bytes 0-3 come from src_a and bytes 4-7 from src_b. Selector bit 3 replicates the sign of the byte.
IR::U32 SelectByte(TranslatorVisitor& v, const IR::U32& src_a, const IR::U32& src_b,
                   const IR::U32& nibble, bool sign_replicate) {
    const IR::U32 index{v.ir.BitFieldExtract(nibble, v.ir.Imm32(0), v.ir.Imm32(3), false)};
    const IR::U1 from_b{v.ir.IGreaterThanEqual(index, v.ir.Imm32(4), false)};
    const IR::U32 src{v.ir.Select(from_b, src_b, src_a)};
    const IR::U32 offset{v.ir.ShiftLeftLogical(v.ir.BitwiseAnd(index, v.ir.Imm32(3)), v.ir.Imm32(3))};
    const IR::U32 value{v.ir.BitFieldExtract(src, offset, v.ir.Imm32(8), false)};
    if (!sign_replicate) {
        return value;
    }
    const IR::U32 sign_offset{v.ir.IAdd(offset, v.ir.Imm32(7))};
    const IR::U32 sign{v.ir.BitFieldExtract(src, sign_offset, v.ir.Imm32(1), true)};
    const IR::U32 sign_byte{v.ir.BitwiseAnd(sign, v.ir.Imm32(0xff))};
    const IR::U32 msb{v.ir.BitFieldExtract(nibble, v.ir.Imm32(3), v.ir.Imm32(1), false)};
    return IR::U32{v.ir.Select(v.ir.INotEqual(msb, v.ir.Imm32(0)), sign_byte, value)};
}

IR::U32 ModeSelector(TranslatorVisitor& v, PermuteMode mode, const IR::U32& selector) {
    const std::array<uint32_t, 4>& table{MODE_SELECTORS[static_cast<size_t>(mode) - 1]};
    if (selector.IsImmediate()) {
        return v.ir.Imm32(table[selector.U32() & 3]);
    }
    const IR::U32 low_bits{v.ir.BitwiseAnd(selector, v.ir.Imm32(3))};
    IR::U32 result{v.ir.Imm32(table[0])};
    for (uint32_t i = 1; i < 4; ++i) {
        result = IR::U32{
            v.ir.Select(v.ir.IEqual(low_bits, v.ir.Imm32(i)), v.ir.Imm32(table[i]), result)};
    }
    return result;
}

void PRMT(TranslatorVisitor& v, uint64_t insn, const IR::U32& selector, const IR::U32& src_b) {
    union {
        uint64_t insn;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_a_reg;
        BitField<48, 4, PermuteMode> mode;
    } const prmt{insn};

    if (prmt.mode > PermuteMode::RC16) {
        throw NotImplementedException("PRMT mode {}", static_cast<uint64_t>(prmt.mode.Value()));
    }
    const IR::U32 src_a{v.X(prmt.src_a_reg)};
    const bool sign_replicate{prmt.mode == PermuteMode::IDX};
    const IR::U32 control{sign_replicate ? selector : ModeSelector(v, prmt.mode, selector)};

    IR::U32 result{};
    for (uint32_t byte = 0; byte < 4; ++byte) {
        IR::U32 nibble;
        if (control.IsImmediate()) {
            nibble = v.ir.Imm32((control.U32() >> (byte * 4)) & 0xf);
        } else {
            nibble = v.ir.BitFieldExtract(control, v.ir.Imm32(byte * 4), v.ir.Imm32(4), false);
        }
        const IR::U32 value{SelectByte(v, src_a, src_b, nibble, sign_replicate)};
        result = byte == 0 ? value
                           : v.ir.BitFieldInsert(result, value, v.ir.Imm32(byte * 8), v.ir.Imm32(8));
    }
    v.X(prmt.dest_reg, result);
}
} // Anonymous namespace

void TranslatorVisitor::PRMT_reg(uint64_t insn) {
    PRMT(*this, insn, GetReg20(insn), GetReg39(insn));
}

void TranslatorVisitor::PRMT_rc(uint64_t insn) {
    PRMT(*this, insn, GetReg39(insn), GetCbuf(insn));
}

void TranslatorVisitor::PRMT_cr(uint64_t insn) {
    PRMT(*this, insn, GetCbuf(insn), GetReg39(insn));
}

void TranslatorVisitor::PRMT_imm(uint64_t insn) {
    PRMT(*this, insn, GetImm20(insn), GetReg39(insn));
}

} // namespace Shader::Maxwell
