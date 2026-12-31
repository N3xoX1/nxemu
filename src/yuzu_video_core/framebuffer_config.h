// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/math_util.h"
#include "yuzu_common/common_funcs.h"
#include <nxemu-module-spec/video.h>

DECLARE_ENUM_FLAG_OPERATORS(VideoTransformFlags);

namespace Tegra {

/**
 * Struct describing framebuffer configuration
 */
struct FramebufferConfig {
    DAddr address{};
    uint32_t offset{};
    uint32_t width{};
    uint32_t height{};
    uint32_t stride{};
    VideoPixelFormat pixel_format{};
    VideoTransformFlags transform_flags{};
    Common::Rectangle<int> crop_rect{};
    VideoBlendMode blending{};
    uint32_t frame_interval_ns{};
};

Common::Rectangle<float> NormalizeCrop(const FramebufferConfig& framebuffer, uint32_t texture_width,
                                     uint32_t texture_height);

/// Texture coordinates of the top left, top right, bottom left and bottom right corners of the
/// screen. The crop has the flips already, this adds the rotation.
std::array<std::array<float, 2>, 4> ScreenTexCoords(
    const Common::Rectangle<float>& crop, VideoTransformFlags transform_flags);

} // namespace Tegra
