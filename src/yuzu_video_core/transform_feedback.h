// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <vector>

#include <cstdint>
#include "yuzu_shader_recompiler/runtime_info.h"
#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon {

struct TransformFeedbackState {
    struct Layout {
        uint32_t stream;
        uint32_t varying_count;
        uint32_t stride;
    };
    /// The shader output that each word of a vertex comes from
    using Varyings = std::array<uint8_t, 128>;

    std::array<Layout, IR::TransformFeedbackBlock::Count> layouts;
    std::array<Varyings, IR::TransformFeedbackBlock::Count> varyings;
};

/// Fills the state from the GPU IR
void RefreshTransformFeedbackState(TransformFeedbackState& state,
                                   const IR::TransformFeedbackBlock& block);

std::pair<std::array<Shader::TransformFeedbackVarying, 256>, uint32_t> MakeTransformFeedbackVaryings(
    const TransformFeedbackState& state);

} // namespace VideoCommon
