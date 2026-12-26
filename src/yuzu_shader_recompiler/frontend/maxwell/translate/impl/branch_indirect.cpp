// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
void Check(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<5, 1, uint64_t> cbuf_mode;
        BitField<6, 1, uint64_t> lmt;
    } const encoding{insn};

    if (encoding.cbuf_mode != 0) {
        throw NotImplementedException("Constant buffer mode");
    }
    if (encoding.lmt != 0) {
        throw NotImplementedException("LMT");
    }
}
} // Anonymous namespace

void TranslatorVisitor::BRX(uint64_t insn) {
    Check(insn);
}

void TranslatorVisitor::JMX(uint64_t insn) {
    Check(insn);
}

} // namespace Shader::Maxwell
