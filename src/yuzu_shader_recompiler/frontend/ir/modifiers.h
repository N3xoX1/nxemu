// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/shader_info.h"

namespace Shader::IR {

enum class FmzMode : uint8_t {
    DontCare, // Not specified for this instruction
    FTZ,      // Flush denorms to zero, NAN is propagated (D3D11, NVN, GL, VK)
    FMZ,      // Flush denorms to zero, x * 0 == 0 (D3D9)
    None,     // Denorms are not flushed, NAN is propagated (nouveau)
};

enum class FpRounding : uint8_t {
    DontCare, // Not specified for this instruction
    RN,       // Round to nearest even,
    RM,       // Round towards negative infinity
    RP,       // Round towards positive infinity
    RZ,       // Round towards zero
};

struct FpControl {
    bool no_contraction{false};
    FpRounding rounding{FpRounding::DontCare};
    FmzMode fmz_mode{FmzMode::DontCare};
};
static_assert(sizeof(FpControl) <= sizeof(uint32_t));

union TextureInstInfo {
    uint32_t raw;
    BitField<0, 16, uint32_t> descriptor_index;
    BitField<16, 3, TextureType> type;
    BitField<19, 1, uint32_t> is_depth;
    BitField<20, 1, uint32_t> has_bias;
    BitField<21, 1, uint32_t> has_lod_clamp;
    BitField<22, 1, uint32_t> relaxed_precision;
    BitField<23, 2, uint32_t> gather_component;
    BitField<25, 2, uint32_t> num_derivatives;
    BitField<27, 3, ImageFormat> image_format;
    BitField<30, 1, uint32_t> ndv_is_active;
};
static_assert(sizeof(TextureInstInfo) <= sizeof(uint32_t));

} // namespace Shader::IR
