// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ir/reg.h"

namespace Shader::Maxwell::LDC {

enum class Mode : uint64_t {
    Default,
    IL,
    IS,
    ISL,
};

enum class Size : uint64_t {
    U8,
    S8,
    U16,
    S16,
    B32,
    B64,
};

union Encoding {
    uint64_t raw;
    BitField<0, 8, IR::Reg> dest_reg;
    BitField<8, 8, IR::Reg> src_reg;
    BitField<20, 16, int64_t> offset;
    BitField<36, 5, uint64_t> index;
    BitField<44, 2, Mode> mode;
    BitField<48, 3, Size> size;
};

} // namespace Shader::Maxwell::LDC
