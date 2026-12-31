// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
void MOV(TranslatorVisitor& v, uint64_t insn, const IR::U32& src, bool is_mov32i = false) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<39, 4, uint64_t> mask;
        BitField<12, 4, uint64_t> mov32i_mask;
    } const mov{insn};

    uint64_t mask = is_mov32i ? mov.mov32i_mask : mov.mask;
    if (mask != 0xf && mask != 0x1) {
        LOG_WARNING(Shader, "(STUBBED) Masked Mov");
        return;
    }
    v.X(mov.dest_reg, src);
}
} // Anonymous namespace

void TranslatorVisitor::MOV_reg(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<0, 8, uint64_t> dest;
        BitField<8, 2, uint64_t> dest_bank;
        BitField<10, 2, uint64_t> source_bank;
        BitField<20, 8, uint64_t> source;
        BitField<39, 4, uint64_t> mask;
        BitField<44, 4, uint64_t> marker;
    } const copy{insn};

    if (env.IsNativeProgram() && copy.mask == 0 && copy.marker == 10) {
        // Copy between register banks
        if (copy.dest_bank > 2 || copy.source_bank > 2) {
            throw NotImplementedException("Invalid register bank");
        }
        X(static_cast<IR::Reg>(copy.dest_bank * 256 + copy.dest),
          X(static_cast<IR::Reg>(copy.source_bank * 256 + copy.source)));
        return;
    }
    MOV(*this, insn, GetReg20(insn));
}

void TranslatorVisitor::MOV_cbuf(uint64_t insn) {
    MOV(*this, insn, GetCbuf(insn));
}

void TranslatorVisitor::MOV_imm(uint64_t insn) {
    MOV(*this, insn, GetImm20(insn));
}

void TranslatorVisitor::MOV32I(uint64_t insn) {
    MOV(*this, insn, GetImm32(insn), true);
}

} // namespace Shader::Maxwell
