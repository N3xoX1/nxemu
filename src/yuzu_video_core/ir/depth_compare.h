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

/// Depth bias units of a draw on a 24-bit guest buffer
// TODO: find what the hardware does. Super Smash Bros. Ultimate looks wrong unless its bias all but
// disappears, and no other game is known to need it. Factor from the yuzu project.
constexpr float D24DepthBiasUnits(float units, uint64_t program_id) {
    constexpr uint64_t SmashUltimate = 0x1006A800016E000ULL;
    if (program_id != SmashUltimate) {
        return units;
    }
    constexpr double factor = 256.0 / static_cast<double>(0x1.ep+127);
    return static_cast<float>(static_cast<double>(units) * factor);
}

} // namespace VideoCommon::IR
