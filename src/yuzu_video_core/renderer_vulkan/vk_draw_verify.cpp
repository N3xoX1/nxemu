// SPDX-License-Identifier: GPL-2.0-or-later

// NXEMU_GPU_IR=verify: the state of the draws again, from the Maxwell registers

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

#include <cstdint>
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/guest_pipeline_registers.h"
#include "yuzu_video_core/renderer_vulkan/surface_clip_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_draw_state.h"

namespace Vulkan {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;
using VideoCommon::DynamicFeatures;
using VideoCommon::FixedPipelineState;

namespace IR = VideoCommon::IR;

namespace {

static_assert(Maxwell::NumViewports == IR::ViewportsBlock::Count);

template <typename T>
bool SameBytes(const T& lhs, const T& rhs) {
    return std::memcmp(&lhs, &rhs, sizeof(T)) == 0;
}

bool IsLowerLeft(const Maxwell& regs) {
    return regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft;
}

VkViewport RegisterViewport(const Device& device, const Maxwell& regs, size_t index, float scale,
                            float depth_offset) {
    const Maxwell::ViewportTransform& src = regs.viewport_transform[index];
    float y = ScaleViewportValue(src.translate_y - src.scale_y, scale);
    float height = ScaleViewportValue(src.scale_y * 2.0f, scale);
    if (IsLowerLeft(regs)) {
        FlipLowerLeftViewportY(
            y, height, ScaleViewportValue(static_cast<float>(regs.surface_clip.height.Value()), scale));
    }
    const float reduce_z = regs.depth_mode == Maxwell::DepthMode::MinusOneToOne ? 1.0f : 0.0f;
    return MakeHostViewport(device, ScaleViewportValue(src.translate_x - src.scale_x, scale), y,
                            ScaleViewportValue(src.scale_x * 2.0f, scale), height,
                            src.translate_z - src.scale_z * reduce_z + depth_offset,
                            src.translate_z + src.scale_z + depth_offset,
                            src.swizzle.y == Maxwell::ViewportSwizzle::NegativeY);
}

VkRect2D RegisterScissor(const Maxwell& regs, size_t index, uint32_t up_scale, uint32_t down_shift) {
    const Maxwell::ScissorTest& src = regs.scissor_test[index];
    if (src.enable == 0) {
        return VkRect2D{.offset = {0, 0},
                        .extent = {static_cast<uint32_t>(std::numeric_limits<int32_t>::max()),
                                   static_cast<uint32_t>(std::numeric_limits<int32_t>::max())}};
    }
    int32_t min_y = src.min_y;
    int32_t max_y = src.max_y;
    if (IsLowerLeft(regs)) {
        FlipLowerLeftScissorY(min_y, max_y, regs.surface_clip.height);
    }
    return MakeScissor(src.min_x, src.max_x, min_y, max_y, up_scale, down_shift);
}

/// A block holds flipped viewports at guest size and the registers are flipped at host size:
/// the two round differently when the resolution is scaled
bool SameViewports(const ViewportList& lhs, const ViewportList& rhs, float scale) {
    if (scale == 1.0f) {
        return std::memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
    }
    const float pixels = scale < 1.0f ? 1.0f : 1.0f / 64.0f;
    const auto close = [pixels](const VkViewport& a, const VkViewport& b) {
        return std::abs(a.x - b.x) <= pixels && std::abs(a.y - b.y) <= pixels &&
               a.width == b.width && a.height == b.height && a.minDepth == b.minDepth &&
               a.maxDepth == b.maxDepth;
    };
    return std::equal(lhs.begin(), lhs.end(), rhs.begin(), close);
}

} // Anonymous namespace

void VerifyViewports(const Device& device, const IR::GraphicsState& graphics,
                     const ViewportList& viewports, float scale, float depth_offset) {
    const Maxwell* const registers = IR::RegistersOf(graphics);
    if (registers == nullptr) {
        return;
    }
    const Maxwell& regs = *registers;
    ViewportList list;
    if (!regs.viewport_scale_offset_enabled) {
        list.fill(SurfaceClipViewport(regs.surface_clip.x, regs.surface_clip.y,
                                      regs.surface_clip.width, regs.surface_clip.height,
                                      IsLowerLeft(regs), scale));
    } else {
        for (size_t index = 0; index < list.size(); ++index) {
            list[index] = RegisterViewport(device, regs, index, scale, depth_offset);
        }
    }
    if (!SameViewports(viewports, list, scale)) {
        IR::ReportBackendMismatch(IR::BlockKind::Viewports);
    }
}

void VerifyScissors(const IR::GraphicsState& graphics, const ScissorList& scissors,
                    uint32_t up_scale, uint32_t down_shift) {
    const Maxwell* const registers = IR::RegistersOf(graphics);
    if (registers == nullptr) {
        return;
    }
    const Maxwell& regs = *registers;
    ScissorList list;
    if (!regs.viewport_scale_offset_enabled) {
        list.fill(SurfaceClipScissor(regs.surface_clip.x, regs.surface_clip.y,
                                     regs.surface_clip.width, regs.surface_clip.height, up_scale,
                                     down_shift));
    } else {
        for (size_t index = 0; index < list.size(); ++index) {
            list[index] = RegisterScissor(regs, index, up_scale, down_shift);
        }
    }
    if (!SameBytes(scissors, list)) {
        IR::ReportBackendMismatch(IR::BlockKind::Viewports);
    }
}

void VerifyDraw(const IR::GraphicsState& graphics, const IR::DrawBlocks& blocks) {
    const Maxwell* const guest = IR::RegistersOf(graphics);
    if (guest == nullptr) {
        return;
    }
    const Maxwell& regs = *guest;
    // Without any dynamic state the key holds nearly all the state of a draw
    FixedPipelineState registers{};
    FixedPipelineState from_blocks{};
    FixedPipelineState::RefreshFlags dirty{true, true, true, true};
    VideoCommon::RefreshFromRegisters(registers, regs, blocks.command.args.topology,
                                      graphics.parameter_source, DynamicFeatures{}, dirty);
    dirty = {true, true, true, true};
    from_blocks.RefreshFromBlocks(blocks, DynamicFeatures{}, dirty);
    const auto check = [](bool same, IR::BlockKind kind) {
        if (!same) {
            IR::ReportBackendMismatch(kind);
        }
    };
    check(registers.raw1 == from_blocks.raw1 && registers.raw2 == from_blocks.raw2 &&
              registers.point_size == from_blocks.point_size &&
              registers.dynamic_state.raw1 == from_blocks.dynamic_state.raw1,
          IR::BlockKind::Raster);
    check(registers.color_formats == from_blocks.color_formats, IR::BlockKind::Targets);
    check(registers.viewport_swizzles == from_blocks.viewport_swizzles, IR::BlockKind::Viewports);
    check(registers.dynamic_state.raw2 == from_blocks.dynamic_state.raw2,
          IR::BlockKind::DepthStencil);
    check(SameBytes(registers.attachments, from_blocks.attachments) &&
              registers.alpha_test_ref == from_blocks.alpha_test_ref,
          IR::BlockKind::Blend);
    check(SameBytes(registers.attributes, from_blocks.attributes) &&
              registers.enabled_divisors == from_blocks.enabled_divisors &&
              registers.binding_divisors == from_blocks.binding_divisors,
          IR::BlockKind::VertexInput);
    check(registers.vertex_strides == from_blocks.vertex_strides, IR::BlockKind::VertexBuffers);
    check(registers.xfb_enabled == from_blocks.xfb_enabled &&
              (registers.xfb_enabled == 0 || SameBytes(registers.xfb_state, from_blocks.xfb_state)),
          IR::BlockKind::TransformFeedback);

    // What is always dynamic. Bit patterns are compared: the registers can hold a NaN.
    const IR::RasterBlock& raster = *blocks.raster;
    const std::array raster_values{raster.line_width, raster.depth_bias_constant,
                                   raster.depth_bias_clamp, raster.depth_bias_slope};
    const std::array raster_registers{
        regs.line_anti_alias_enable != 0 ? regs.line_width_smooth : regs.line_width_aliased,
        regs.depth_bias / 2.0f, regs.depth_bias_clamp, regs.slope_scale_depth_bias};
    check(SameBytes(raster_values, raster_registers) &&
              (raster.count_samples != 0) == (regs.zpass_pixel_count_enable != 0),
          IR::BlockKind::Raster);

    const std::array blend_registers{regs.blend_color.r, regs.blend_color.g, regs.blend_color.b,
                                     regs.blend_color.a};
    check(SameBytes(blocks.blend->constants, blend_registers), IR::BlockKind::Blend);

    const IR::DepthStencilBlock& depth_stencil = *blocks.depth_stencil;
    const bool two_sided = regs.stencil_two_side_enable != 0;
    const std::array stencil_values{depth_stencil.front.reference, depth_stencil.front.write_mask,
                                    depth_stencil.front.compare_mask, depth_stencil.back.reference,
                                    depth_stencil.back.write_mask, depth_stencil.back.compare_mask};
    const std::array<uint32_t, 6> stencil_registers{
        regs.stencil_front_ref,
        regs.stencil_front_mask,
        regs.stencil_front_func_mask,
        two_sided ? regs.stencil_back_ref : regs.stencil_front_ref,
        two_sided ? regs.stencil_back_mask : regs.stencil_front_mask,
        two_sided ? regs.stencil_back_func_mask : regs.stencil_front_func_mask};
    const std::array bounds{depth_stencil.min_bounds, depth_stencil.max_bounds};
    const std::array bounds_registers{regs.depth_bounds[0], regs.depth_bounds[1]};
    check(stencil_values == stencil_registers && SameBytes(bounds, bounds_registers),
          IR::BlockKind::DepthStencil);

    bool same_captures = true;
    for (size_t index = 0; index < IR::TransformFeedbackBlock::Count; ++index) {
        const Maxwell::TransformFeedback::Buffer& capture = regs.transform_feedback.buffers[index];
        const IR::TransformFeedbackBlock::Buffer& buffer = blocks.transform_feedback->buffers[index];
        same_captures &= regs.transform_feedback_enabled == 0 ||
                         (buffer.address == capture.Address() + capture.start_offset &&
                          buffer.size == capture.size &&
                          (buffer.enable != 0) == (capture.enable != 0));
    }
    check(same_captures, IR::BlockKind::TransformFeedback);

    const IR::ResourceTablesBlock& tables = *blocks.resource_tables;
    const bool linked = regs.sampler_binding ==
                        Maxwell::SamplerBinding::ViaHeaderBinding;
    check(tables.images == regs.tex_header.Address() &&
              tables.samplers == regs.tex_sampler.Address() &&
              tables.last_image == regs.tex_header.limit &&
              tables.last_sampler == (linked ? regs.tex_header.limit : regs.tex_sampler.limit) &&
              (tables.linked_samplers != 0) == linked,
          IR::BlockKind::ResourceTables);
}

} // namespace Vulkan
