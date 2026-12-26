// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class Mode : uint64_t {
    Dimension = 1,
    TextureType = 2,
    SamplePos = 5,
};

IR::Value Query(TranslatorVisitor& v, const IR::U32& handle, Mode mode, IR::Reg src_reg, uint64_t mask) {
    switch (mode) {
    case Mode::Dimension: {
        const bool needs_num_mips{((mask >> 3) & 1) != 0};
        const IR::U1 skip_mips{v.ir.Imm1(!needs_num_mips)};
        const IR::U32 lod{v.X(src_reg)};
        return v.ir.ImageQueryDimension(handle, lod, skip_mips);
    }
    case Mode::TextureType: {
        // Only the sample count (third component) is supported. The other
        // components hold the texture type, which shaders rarely read: they read zero.
        if ((mask & 0b1011) != 0) {
            LOG_WARNING(Shader, "Texture type query mask {:#x} reads zero", mask);
        }
        const IR::U32 zero{v.ir.Imm32(0)};
        if ((mask & 0b0100) == 0) {
            return v.ir.CompositeConstruct(zero, zero, zero, zero);
        }
        return v.ir.CompositeConstruct(zero, zero, v.ir.ImageQuerySamples(handle), zero);
    }
    case Mode::SamplePos:
    default:
        throw NotImplementedException("Mode {}", mode);
    }
}

void Impl(TranslatorVisitor& v, uint64_t insn, std::optional<uint32_t> cbuf_offset) {
    union {
        uint64_t raw;
        BitField<49, 1, uint64_t> nodep;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<22, 3, Mode> mode;
        BitField<31, 4, uint64_t> mask;
    } const txq{insn};

    IR::Reg src_reg{txq.src_reg};
    IR::U32 handle;
    if (cbuf_offset) {
        handle = v.ir.Imm32(*cbuf_offset);
    } else {
        handle = v.X(src_reg);
        ++src_reg;
    }
    const IR::Value query{Query(v, handle, txq.mode, src_reg, txq.mask)};
    IR::Reg dest_reg{txq.dest_reg};
    for (int element = 0; element < 4; ++element) {
        if (((txq.mask >> element) & 1) == 0) {
            continue;
        }
        v.X(dest_reg, IR::U32{v.ir.CompositeExtract(query, static_cast<size_t>(element))});
        ++dest_reg;
    }
}
} // Anonymous namespace

void TranslatorVisitor::TXQ(uint64_t insn) {
    union {
        uint64_t raw;
        BitField<36, 13, uint64_t> cbuf_offset;
    } const txq{insn};

    Impl(*this, insn, static_cast<uint32_t>(txq.cbuf_offset * 4));
}

void TranslatorVisitor::TXQ_b(uint64_t insn) {
    Impl(*this, insn, std::nullopt);
}

} // namespace Shader::Maxwell
