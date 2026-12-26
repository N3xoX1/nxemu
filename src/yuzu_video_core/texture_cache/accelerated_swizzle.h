// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include <cstdint>
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon::Accelerated {

struct BlockLinearSwizzle2DParams {
    alignas(16) std::array<uint32_t, 3> origin;
    alignas(16) std::array<int32_t, 3> destination;
    uint32_t bytes_per_block_log2;
    uint32_t layer_stride;
    uint32_t block_size;
    uint32_t x_shift;
    uint32_t block_height;
    uint32_t block_height_mask;
};

struct BlockLinearSwizzle3DParams {
    std::array<uint32_t, 3> origin;
    std::array<int32_t, 3> destination;
    uint32_t bytes_per_block_log2;
    uint32_t slice_size;
    uint32_t block_size;
    uint32_t x_shift;
    uint32_t block_height;
    uint32_t block_height_mask;
    uint32_t block_depth;
    uint32_t block_depth_mask;
};

[[nodiscard]] BlockLinearSwizzle2DParams MakeBlockLinearSwizzle2DParams(
    const SwizzleParameters& swizzle, const ImageInfo& info);

[[nodiscard]] BlockLinearSwizzle3DParams MakeBlockLinearSwizzle3DParams(
    const SwizzleParameters& swizzle, const ImageInfo& info);

} // namespace VideoCommon::Accelerated
