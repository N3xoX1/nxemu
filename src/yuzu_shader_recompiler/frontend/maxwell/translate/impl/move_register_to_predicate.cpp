// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class Mode : uint64_t {
    PR,
    CC,
};

void SetFlag(IR::IREmitter& ir, const IR::U1& inv_mask_bit, const IR::U1& src_bit, uint32_t index) {
    switch (index) {
    case 0:
        return ir.SetZFlag(IR::U1{ir.Select(inv_mask_bit, ir.GetZFlag(), src_bit)});
    case 1:
        return ir.SetSFlag(IR::U1{ir.Select(inv_mask_bit, ir.GetSFlag(), src_bit)});
    case 2:
        return ir.SetCFlag(IR::U1{ir.Select(inv_mask_bit, ir.GetCFlag(), src_bit)});
    case 3:
        return ir.SetOFlag(IR::U1{ir.Select(inv_mask_bit, ir.GetOFlag(), src_bit)});
    default:
        throw LogicError("Unreachable R2P index");
    }
}

void R2P(TranslatorVisitor& v, uint64_t insn, const IR::U32& mask) {
    union {
        uint64_t raw;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<40, 1, Mode> mode;
        BitField<41, 2, uint64_t> byte_selector;
    } const r2p{insn};
    const IR::U32 src{v.X(r2p.src_reg)};
    const IR::U32 count{v.ir.Imm32(1)};
    const IR::U32 zero{v.ir.Imm32(0)};
    const bool pr_mode{r2p.mode == Mode::PR};
    const uint32_t num_items{pr_mode ? 7U : 4U};
    const uint32_t offset_base{static_cast<uint32_t>(r2p.byte_selector) * 8};
    // Plain compares, not GetZeroFromOp: constant propagation does not fold an instruction with a
    // pseudo-operation.
    const auto read_bit = [&](uint32_t index) {
        const IR::U32 offset{v.ir.Imm32(offset_base + index)};
        return v.ir.INotEqual(v.ir.BitFieldExtract(src, offset, count, false), zero);
    };
    if (mask.IsImmediate()) {
        // Only the predicates or flags the mask selects change.
        const uint32_t mask_bits{mask.U32()};
        for (uint32_t index = 0; index < num_items; ++index) {
            if (((mask_bits >> index) & 1) == 0) {
                continue;
            }
            if (pr_mode) {
                v.ir.SetPred(IR::Pred{index}, read_bit(index));
            } else {
                SetFlag(v.ir, v.ir.Imm1(false), read_bit(index), index);
            }
        }
        return;
    }
    for (uint32_t index = 0; index < num_items; ++index) {
        const IR::U1 src_bit{read_bit(index)};
        const IR::U32 mask_bfe{v.ir.BitFieldExtract(mask, v.ir.Imm32(index), count, false)};
        const IR::U1 inv_mask_bit{v.ir.IEqual(mask_bfe, zero)};
        if (pr_mode) {
            const IR::Pred pred{index};
            v.ir.SetPred(pred, IR::U1{v.ir.Select(inv_mask_bit, v.ir.GetPred(pred), src_bit)});
        } else {
            SetFlag(v.ir, inv_mask_bit, src_bit, index);
        }
    }
}
} // Anonymous namespace

void TranslatorVisitor::R2P_reg(uint64_t insn) {
    R2P(*this, insn, GetReg20(insn));
}

void TranslatorVisitor::R2P_cbuf(uint64_t insn) {
    R2P(*this, insn, GetCbuf(insn));
}

void TranslatorVisitor::R2P_imm(uint64_t insn) {
    R2P(*this, insn, GetImm20(insn));
}

} // namespace Shader::Maxwell
