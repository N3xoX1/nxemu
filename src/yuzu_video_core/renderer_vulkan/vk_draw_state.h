// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Viewports and scissors of the GPU IR blocks, as the host takes them

#include <array>
#include <cstddef>

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/draw_blocks.h"

namespace Vulkan {

class Device;

using ViewportList = std::array<VkViewport, VideoCommon::IR::ViewportsBlock::Count>;
using ScissorList = std::array<VkRect2D, VideoCommon::IR::ViewportsBlock::Count>;

/// A guest coordinate or size in host pixels
[[nodiscard]] float ScaleViewportValue(float value, float scale);

/// A viewport in host pixels, adapted to what the host can do
[[nodiscard]] VkViewport MakeHostViewport(const Device& device, float x, float y, float width,
                                          float height, float min_depth, float max_depth,
                                          bool negative_y);

/// Host viewport of a guest viewport, with its coordinates multiplied by scale
[[nodiscard]] VkViewport GetViewportState(const Device& device,
                                          const VideoCommon::IR::ViewportsBlock& block,
                                          size_t index, float scale, float depth_offset);

/// Rows go down from the top of the surface
[[nodiscard]] VkRect2D MakeScissor(int32_t min_x, int32_t max_x, int32_t min_y, int32_t max_y, uint32_t up_scale,
                                   uint32_t down_shift);

/// Scissor of the guest, everything when it does not cut
[[nodiscard]] VkRect2D GetScissorState(const VideoCommon::IR::ViewportsBlock& block, size_t index,
                                       uint32_t up_scale, uint32_t down_shift);

/// What cuts the draws of a block with whole_render_area
[[nodiscard]] VkRect2D RenderAreaScissor(const VideoCommon::IR::ViewportsBlock& block,
                                         uint32_t up_scale, uint32_t down_shift);

// NXEMU_GPU_IR=verify: what comes from the blocks is compared with what the registers give, and
// the differences are counted (vk_draw_verify.cpp)

void VerifyDraw(const VideoCommon::IR::GraphicsState& graphics,
                const VideoCommon::IR::DrawBlocks& blocks);
void VerifyViewports(const Device& device, const VideoCommon::IR::GraphicsState& graphics,
                     const ViewportList& viewports, float scale, float depth_offset);
void VerifyScissors(const VideoCommon::IR::GraphicsState& graphics, const ScissorList& scissors,
                    uint32_t up_scale, uint32_t down_shift);

} // namespace Vulkan
