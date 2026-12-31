// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_common/fence.h"
#include "common/math_util.h"
#include "yuzu_common/nvdata.h"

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
    Service::android::PixelFormat pixel_format{};
    Service::android::BufferTransformFlags transform_flags{};
    Common::Rectangle<int> crop_rect{};
    BlendMode blending{};
    uint32_t frame_interval_ns{};
    uint32_t block_height_log2{4};
};

Common::Rectangle<float> NormalizeCrop(const FramebufferConfig& framebuffer, uint32_t texture_width,
                                     uint32_t texture_height);

} // namespace Tegra
