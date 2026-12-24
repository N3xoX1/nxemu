// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include "yuzu_common/common_types.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/maxwell/direct_output.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class Mode : u64 {
    Default,
    Patch,
    Prim,
    Attr,
};

enum class Shift : u64 {
    Default,
    U16,
    B32,
};

} // Anonymous namespace

void TranslatorVisitor::ISBERD(u64 insn) {
    union {
        u64 raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<31, 1, u64> skew;
        BitField<32, 1, u64> o;
        BitField<33, 2, Mode> mode;
        BitField<47, 2, Shift> shift;
    } const isberd{insn};

    if (isberd.skew != 0) {
        throw NotImplementedException("SKEW");
    }
    if (isberd.o != 0) {
        if (env.ShaderStage() != Stage::TessellationControl) {
            throw NotImplementedException("O");
        }
        // Read to write the outputs without AST. Only the layout of the buffer matters: the other
        // words are patch outputs, copied to a part of the buffer that nothing reads.
        const IR::U32 address{X(isberd.src_reg)};
        const auto value_at = [&](u32 expected, u32 value, const IR::U32& other) {
            return IR::U32{ir.Select(ir.IEqual(address, ir.Imm32(expected)), ir.Imm32(value), other)};
        };
        const bool reads_layout{isberd.mode == Mode::Default && isberd.shift == Shift::Default};
        X(isberd.dest_reg,
          reads_layout ? value_at(DirectOutput::HEADER_SIZE_ADDRESS, DirectOutput::HEADER_SIZE,
                                  value_at(DirectOutput::LANES_ADDRESS, DirectOutput::LANES,
                                           ir.Imm32(0)))
                       : ir.Imm32(0));
        return;
    }
    if (isberd.mode != Mode::Default) {
        throw NotImplementedException("Mode {}", isberd.mode.Value());
    }
    if (isberd.shift != Shift::Default) {
        throw NotImplementedException("Shift {}", isberd.shift.Value());
    }
    X(isberd.dest_reg, X(isberd.src_reg));
}

} // namespace Shader::Maxwell
