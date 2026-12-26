// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class MaxShift : uint64_t {
    U32,
    Undefined,
    U64,
    S64,
};

IR::U64 PackedShift(IR::IREmitter& ir, const IR::U64& packed_int, const IR::U32& safe_shift,
                    bool right_shift, bool is_signed) {
    if (!right_shift) {
        return ir.ShiftLeftLogical(packed_int, safe_shift);
    }
    if (is_signed) {
        return ir.ShiftRightArithmetic(packed_int, safe_shift);
    }
    return ir.ShiftRightLogical(packed_int, safe_shift);
}

void SHF(TranslatorVisitor& v, uint64_t insn, const IR::U32& shift, const IR::U32& high_bits,
         bool right_shift) {
    union {
        uint64_t insn;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> lo_bits_reg;
        BitField<37, 2, MaxShift> max_shift;
        BitField<47, 1, uint64_t> cc;
        BitField<48, 1, uint64_t> high;
        BitField<49, 1, uint64_t> x_mode;
        BitField<50, 1, uint64_t> wrap;
    } const shf{insn};

    if (shf.cc != 0) {
        throw NotImplementedException("SHF CC");
    }
    if (shf.x_mode != 0) {
        throw NotImplementedException("SHF X Mode");
    }
    // .HI (bit 48) makes SHF.R keep the high word of the shifted hi:lo. SHF.L with .HI is not a
    // valid encoding.
    if (shf.high != 0 && !right_shift) {
        throw NotImplementedException("SHF.L HI");
    }
    if (shf.max_shift == MaxShift::Undefined) {
        throw NotImplementedException("SHF Use of undefined MaxShift value");
    }
    const IR::U32 low_bits{v.X(shf.lo_bits_reg)};
    const IR::U64 packed_int{v.ir.PackUint2x32(v.ir.CompositeConstruct(low_bits, high_bits))};
    const bool is_64bit{shf.max_shift != MaxShift::U32};
    const IR::U32 safe_shift{shf.wrap != 0 ? v.ir.BitwiseAnd(shift, v.ir.Imm32(is_64bit ? 63 : 31))
                                           : v.ir.UMin(shift, v.ir.Imm32(is_64bit ? 63 : 32))};

    const bool is_signed{shf.max_shift == MaxShift::S64};
    const IR::U64 shifted_value{PackedShift(v.ir, packed_int, safe_shift, right_shift, is_signed)};
    const IR::Value unpacked_value{v.ir.UnpackUint2x32(shifted_value)};

    const bool high_word{!right_shift || shf.high != 0};
    IR::U32 result{v.ir.CompositeExtract(unpacked_value, high_word ? 1 : 0)};
    // Without .W the 64-bit forms clamp the amount at 64, and SPIR-V leaves a 64-bit shift by 64
    // undefined. The shift by at most 63 already fills every bit with the sign; logical shifts
    // of 64 or more give zero.
    if (is_64bit && shf.wrap == 0 && !(right_shift && is_signed)) {
        const IR::U1 in_range{v.ir.ILessThan(shift, v.ir.Imm32(64), false)};
        result = IR::U32{v.ir.Select(in_range, result, v.ir.Imm32(0))};
    }
    v.X(shf.dest_reg, result);
}

// The amount is the 6 bits at 20-25. GetImm20 would also read bits 37-38, which hold MaxShift.
IR::U32 ShiftImmediate(TranslatorVisitor& v, uint64_t insn) {
    union {
        uint64_t insn;
        BitField<20, 6, uint64_t> amount;
    } const imm{insn};
    return v.ir.Imm32(static_cast<uint32_t>(imm.amount));
}
} // Anonymous namespace

void TranslatorVisitor::SHF_l_reg(uint64_t insn) {
    SHF(*this, insn, GetReg20(insn), GetReg39(insn), false);
}

void TranslatorVisitor::SHF_l_imm(uint64_t insn) {
    SHF(*this, insn, ShiftImmediate(*this, insn), GetReg39(insn), false);
}

void TranslatorVisitor::SHF_r_reg(uint64_t insn) {
    SHF(*this, insn, GetReg20(insn), GetReg39(insn), true);
}

void TranslatorVisitor::SHF_r_imm(uint64_t insn) {
    SHF(*this, insn, ShiftImmediate(*this, insn), GetReg39(insn), true);
}

} // namespace Shader::Maxwell
