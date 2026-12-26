// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {

enum class BitSize : uint64_t {
    B32,
    B64,
    B96,
    B128,
};

void TranslatorVisitor::AL2P(uint64_t inst) {
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> result_register;
        BitField<8, 8, IR::Reg> indexing_register;
        BitField<20, 11, int64_t> offset;
        BitField<47, 2, BitSize> bitsize;
    } al2p{inst};
    if (al2p.bitsize != BitSize::B32) {
        throw NotImplementedException("BitSize {}", al2p.bitsize.Value());
    }
    const IR::U32 converted_offset{ir.Imm32(static_cast<uint32_t>(al2p.offset.Value()))};
    const IR::U32 result{ir.IAdd(X(al2p.indexing_register), converted_offset)};
    X(al2p.result_register, result);
}

} // namespace Shader::Maxwell
