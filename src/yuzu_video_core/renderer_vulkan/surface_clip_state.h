// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <vulkan/vulkan_core.h>
#include <cstdint>

namespace Vulkan {
// A lower-left window counts rows up from the bottom of the surface clip. Viewports, scissors
// and the fragment Y coordinate are all mirrored around that height so they stay aligned.
inline void FlipLowerLeftViewportY(float& y, float& height, float clip_height) {
    y = clip_height - y;
    height = -height;
}
inline void FlipLowerLeftScissorY(int32_t& min_y, int32_t& max_y, int32_t clip_height) {
    const int32_t flipped_min = clip_height - max_y;
    max_y = clip_height - min_y;
    min_y = flipped_min;
}
// Pixel-space vertices are normalized against the guest's logical surface clip.
// The corresponding host viewport/scissor must still cover the scaled target.
inline VkViewport SurfaceClipViewport(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                     bool lower_left, float scale) {
    const float host_height = std::max(1.0f, float(height) * scale);
    return VkViewport{
        .x = float(x) * scale,
        .y = float(y) * scale + (lower_left ? host_height : 0.0f),
        .width = std::max(1.0f, float(width) * scale),
        .height = lower_left ? -host_height : host_height,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
}
inline VkRect2D SurfaceClipScissor(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                 uint32_t up_scale, uint32_t down_shift) {
    // Floor the start and ceil the end so fractional scales cover the whole viewport.
    const uint64_t round_up = (uint64_t{1} << down_shift) - 1;
    const auto floor_scaled = [=](uint64_t value) { return uint32_t((value * up_scale) >> down_shift); };
    const auto ceil_scaled = [=](uint64_t value) {
        return uint32_t((value * up_scale + round_up) >> down_shift);
    };
    const uint32_t left = floor_scaled(x);
    const uint32_t top = floor_scaled(y);
    const uint32_t right = ceil_scaled(uint64_t(x) + width);
    const uint32_t bottom = ceil_scaled(uint64_t(y) + height);
    return VkRect2D{
        .offset = {static_cast<int32_t>(left), static_cast<int32_t>(top)},
        .extent = {std::max(1U, right - left), std::max(1U, bottom - top)},
    };
}
}
