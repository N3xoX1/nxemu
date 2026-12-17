// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// For hosts that keep 24-bit depth buffers in a floating point format

#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/surface.h"

namespace VideoCommon::IR {

constexpr bool IsD24(VideoCore::Surface::PixelFormat format) {
    using VideoCore::Surface::PixelFormat;
    return format == PixelFormat::S8_UINT_D24_UNORM || format == PixelFormat::D24_UNORM_S8_UINT ||
           format == PixelFormat::X8_D24_UNORM;
}

/// The depth offset that lets ordered, read-only depth tests pass on values a 24-bit buffer would
/// store as equal
// TODO: confirm on AMD for safety
constexpr float D24CompareOffset(const TargetsBlock& targets, const DepthStencilBlock& state) {
    if (state.depth_test == 0 || state.depth_write != 0 || !IsD24(targets.depth_format)) {
        return 0.0f;
    }
    constexpr float step = 1.0f / 16777215.0f;
    switch (state.depth_compare) {
    case CompareOp::GreaterEqual:
        return step;
    case CompareOp::LessEqual:
        return -step;
    default:
        return 0.0f;
    }
}

} // namespace VideoCommon::IR
