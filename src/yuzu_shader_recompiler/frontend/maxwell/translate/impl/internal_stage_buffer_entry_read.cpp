// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class Mode : uint64_t {
    Default,
    Patch,
    Prim,
    Attr,
};

enum class Shift : uint64_t {
    Default,
    U16,
    B32,
};

} // Anonymous namespace

void TranslatorVisitor::ISBERD(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<31, 1, uint64_t> skew;
        BitField<32, 1, uint64_t> o;
        BitField<33, 2, Mode> mode;
        BitField<47, 2, Shift> shift;
    } const isberd{insn};

    if (isberd.skew != 0) {
        throw NotImplementedException("SKEW");
    }
    if (isberd.o != 0) {
        throw NotImplementedException("O");
    }
    if (isberd.mode != Mode::Default) {
        throw NotImplementedException("Mode {}", isberd.mode.Value());
    }
    if (isberd.shift != Shift::Default) {
        throw NotImplementedException("Shift {}", isberd.shift.Value());
    }
    X(isberd.dest_reg, X(isberd.src_reg));
}

// Pseudo instruction for the ISBERD/ISBEWR of Switch 2 task and mesh programs (see
// frontend/ampere/lower_to_maxwell.h). Addresses are linear bytes in the stage buffer: reads come
// from the input attribute region, or with .O from the output attribute region the program has
// written; writes go to the output attribute or map region.
void TranslatorVisitor::ISBE_nx2(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> reg;
        BitField<8, 8, IR::Reg> address_reg;
        BitField<20, 24, uint64_t> offset;
        BitField<44, 1, uint64_t> is_32;
        BitField<45, 1, uint64_t> attribute;
        BitField<47, 1, uint64_t> output;
        BitField<48, 1, uint64_t> write;
    } const isbe{insn};

    const Stage stage{env.ShaderStage()};
    if (stage != Stage::Task && stage != Stage::Mesh) {
        throw NotImplementedException("Stage buffer access outside task and mesh programs");
    }
    const IR::U32 address{ir.IAdd(X(isbe.address_reg), ir.Imm32(static_cast<uint32_t>(isbe.offset)))};
    if (isbe.write == 0) {
        X(isbe.reg, isbe.output != 0 ? ir.IsbeReadOutput(address) : ir.IsbeRead(address));
        return;
    }
    const IR::U32 value{X(isbe.reg)};
    if (isbe.attribute != 0) {
        if (isbe.is_32 == 0) {
            throw NotImplementedException("U8 stage buffer attribute write");
        }
        ir.IsbeWriteAttribute(address, value);
    } else if (isbe.is_32 != 0) {
        ir.IsbeWriteMapU32(address, value);
    } else {
        ir.IsbeWriteMapU8(address, value);
    }
}

} // namespace Shader::Maxwell
