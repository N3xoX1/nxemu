// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/guest_pipeline_registers.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "common/bit_cast.h"
#include "common/polyfill_ranges.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/surface.h"

namespace VideoCommon {
namespace RegisterNumbers {

uint32_t PackComparisonOp(Maxwell::ComparisonOp op) noexcept {
    // OpenGL enums go from 0x200 to 0x207 and the others from 1 to 8
    // If we subtract 0x200 to OpenGL enums and 1 to the others we get a 0-7 range.
    // Perfect for a hash.
    const uint32_t value = static_cast<uint32_t>(op);
    return value - (value >= 0x200 ? 0x200 : 1);
}

Maxwell::ComparisonOp UnpackComparisonOp(uint32_t packed) noexcept {
    // Read PackComparisonOp for the logic behind this.
    return static_cast<Maxwell::ComparisonOp>(packed + 1);
}

uint32_t PackStencilOp(Maxwell::StencilOp::Op op) noexcept {
    switch (op) {
    case Maxwell::StencilOp::Op::Keep_D3D:
    case Maxwell::StencilOp::Op::Keep_GL:
        return 0;
    case Maxwell::StencilOp::Op::Zero_D3D:
    case Maxwell::StencilOp::Op::Zero_GL:
        return 1;
    case Maxwell::StencilOp::Op::Replace_D3D:
    case Maxwell::StencilOp::Op::Replace_GL:
        return 2;
    case Maxwell::StencilOp::Op::IncrSaturate_D3D:
    case Maxwell::StencilOp::Op::IncrSaturate_GL:
        return 3;
    case Maxwell::StencilOp::Op::DecrSaturate_D3D:
    case Maxwell::StencilOp::Op::DecrSaturate_GL:
        return 4;
    case Maxwell::StencilOp::Op::Invert_D3D:
    case Maxwell::StencilOp::Op::Invert_GL:
        return 5;
    case Maxwell::StencilOp::Op::Incr_D3D:
    case Maxwell::StencilOp::Op::Incr_GL:
        return 6;
    case Maxwell::StencilOp::Op::Decr_D3D:
    case Maxwell::StencilOp::Op::Decr_GL:
        return 7;
    }
    return 0;
}

Maxwell::StencilOp::Op UnpackStencilOp(uint32_t packed) noexcept {
    static constexpr std::array LUT = {
        Maxwell::StencilOp::Op::Keep_D3D,         Maxwell::StencilOp::Op::Zero_D3D,
        Maxwell::StencilOp::Op::Replace_D3D,      Maxwell::StencilOp::Op::IncrSaturate_D3D,
        Maxwell::StencilOp::Op::DecrSaturate_D3D, Maxwell::StencilOp::Op::Invert_D3D,
        Maxwell::StencilOp::Op::Incr_D3D,         Maxwell::StencilOp::Op::Decr_D3D};
    return LUT[packed];
}

uint32_t PackCullFace(Maxwell::CullFace cull) noexcept {
    // FrontAndBack is 0x408, by subtracting 0x406 in it we get 2.
    // Individual cull faces are in 0x404 and 0x405, subtracting 0x404 we get 0 and 1.
    const uint32_t value = static_cast<uint32_t>(cull);
    return value - (value == 0x408 ? 0x406 : 0x404);
}

Maxwell::CullFace UnpackCullFace(uint32_t packed) noexcept {
    static constexpr std::array LUT = {Maxwell::CullFace::Front, Maxwell::CullFace::Back,
                                       Maxwell::CullFace::FrontAndBack};
    return LUT[packed];
}

uint32_t PackFrontFace(Maxwell::FrontFace face) noexcept {
    return static_cast<uint32_t>(face) - 0x900;
}

Maxwell::FrontFace UnpackFrontFace(uint32_t packed) noexcept {
    return static_cast<Maxwell::FrontFace>(packed + 0x900);
}

uint32_t PackPolygonMode(Maxwell::PolygonMode mode) noexcept {
    return static_cast<uint32_t>(mode) - 0x1B00;
}

Maxwell::PolygonMode UnpackPolygonMode(uint32_t packed) noexcept {
    return static_cast<Maxwell::PolygonMode>(packed + 0x1B00);
}

uint32_t PackLogicOp(Maxwell::LogicOp::Op op) noexcept {
    return static_cast<uint32_t>(op) - 0x1500;
}

Maxwell::LogicOp::Op UnpackLogicOp(uint32_t packed) noexcept {
    return static_cast<Maxwell::LogicOp::Op>(packed + 0x1500);
}

uint32_t PackBlendEquation(Maxwell::Blend::Equation equation) noexcept {
    switch (equation) {
    case Maxwell::Blend::Equation::Add_D3D:
    case Maxwell::Blend::Equation::Add_GL:
        return 0;
    case Maxwell::Blend::Equation::Subtract_D3D:
    case Maxwell::Blend::Equation::Subtract_GL:
        return 1;
    case Maxwell::Blend::Equation::ReverseSubtract_D3D:
    case Maxwell::Blend::Equation::ReverseSubtract_GL:
        return 2;
    case Maxwell::Blend::Equation::Min_D3D:
    case Maxwell::Blend::Equation::Min_GL:
        return 3;
    case Maxwell::Blend::Equation::Max_D3D:
    case Maxwell::Blend::Equation::Max_GL:
        return 4;
    }
    return 0;
}

Maxwell::Blend::Equation UnpackBlendEquation(uint32_t packed) noexcept {
    static constexpr std::array LUT = {
        Maxwell::Blend::Equation::Add_D3D, Maxwell::Blend::Equation::Subtract_D3D,
        Maxwell::Blend::Equation::ReverseSubtract_D3D, Maxwell::Blend::Equation::Min_D3D,
        Maxwell::Blend::Equation::Max_D3D};
    return LUT[packed];
}

uint32_t PackBlendFactor(Maxwell::Blend::Factor factor) noexcept {
    switch (factor) {
    case Maxwell::Blend::Factor::Zero_D3D:
    case Maxwell::Blend::Factor::Zero_GL:
        return 0;
    case Maxwell::Blend::Factor::One_D3D:
    case Maxwell::Blend::Factor::One_GL:
        return 1;
    case Maxwell::Blend::Factor::SourceColor_D3D:
    case Maxwell::Blend::Factor::SourceColor_GL:
        return 2;
    case Maxwell::Blend::Factor::OneMinusSourceColor_D3D:
    case Maxwell::Blend::Factor::OneMinusSourceColor_GL:
        return 3;
    case Maxwell::Blend::Factor::SourceAlpha_D3D:
    case Maxwell::Blend::Factor::SourceAlpha_GL:
        return 4;
    case Maxwell::Blend::Factor::OneMinusSourceAlpha_D3D:
    case Maxwell::Blend::Factor::OneMinusSourceAlpha_GL:
        return 5;
    case Maxwell::Blend::Factor::DestAlpha_D3D:
    case Maxwell::Blend::Factor::DestAlpha_GL:
        return 6;
    case Maxwell::Blend::Factor::OneMinusDestAlpha_D3D:
    case Maxwell::Blend::Factor::OneMinusDestAlpha_GL:
        return 7;
    case Maxwell::Blend::Factor::DestColor_D3D:
    case Maxwell::Blend::Factor::DestColor_GL:
        return 8;
    case Maxwell::Blend::Factor::OneMinusDestColor_D3D:
    case Maxwell::Blend::Factor::OneMinusDestColor_GL:
        return 9;
    case Maxwell::Blend::Factor::SourceAlphaSaturate_D3D:
    case Maxwell::Blend::Factor::SourceAlphaSaturate_GL:
        return 10;
    case Maxwell::Blend::Factor::Source1Color_D3D:
    case Maxwell::Blend::Factor::Source1Color_GL:
        return 11;
    case Maxwell::Blend::Factor::OneMinusSource1Color_D3D:
    case Maxwell::Blend::Factor::OneMinusSource1Color_GL:
        return 12;
    case Maxwell::Blend::Factor::Source1Alpha_D3D:
    case Maxwell::Blend::Factor::Source1Alpha_GL:
        return 13;
    case Maxwell::Blend::Factor::OneMinusSource1Alpha_D3D:
    case Maxwell::Blend::Factor::OneMinusSource1Alpha_GL:
        return 14;
    case Maxwell::Blend::Factor::BlendFactor_D3D:
    case Maxwell::Blend::Factor::ConstantColor_GL:
        return 15;
    case Maxwell::Blend::Factor::OneMinusBlendFactor_D3D:
    case Maxwell::Blend::Factor::OneMinusConstantColor_GL:
        return 16;
    case Maxwell::Blend::Factor::BothSourceAlpha_D3D:
    case Maxwell::Blend::Factor::ConstantAlpha_GL:
        return 17;
    case Maxwell::Blend::Factor::OneMinusBothSourceAlpha_D3D:
    case Maxwell::Blend::Factor::OneMinusConstantAlpha_GL:
        return 18;
    }
    UNIMPLEMENTED_MSG("Unknown blend factor {}", static_cast<uint32_t>(factor));
    return 0;
}

Maxwell::Blend::Factor UnpackBlendFactor(uint32_t packed) noexcept {
    static constexpr std::array LUT = {
        Maxwell::Blend::Factor::Zero_D3D,
        Maxwell::Blend::Factor::One_D3D,
        Maxwell::Blend::Factor::SourceColor_D3D,
        Maxwell::Blend::Factor::OneMinusSourceColor_D3D,
        Maxwell::Blend::Factor::SourceAlpha_D3D,
        Maxwell::Blend::Factor::OneMinusSourceAlpha_D3D,
        Maxwell::Blend::Factor::DestAlpha_D3D,
        Maxwell::Blend::Factor::OneMinusDestAlpha_D3D,
        Maxwell::Blend::Factor::DestColor_D3D,
        Maxwell::Blend::Factor::OneMinusDestColor_D3D,
        Maxwell::Blend::Factor::SourceAlphaSaturate_D3D,
        Maxwell::Blend::Factor::Source1Color_D3D,
        Maxwell::Blend::Factor::OneMinusSource1Color_D3D,
        Maxwell::Blend::Factor::Source1Alpha_D3D,
        Maxwell::Blend::Factor::OneMinusSource1Alpha_D3D,
        Maxwell::Blend::Factor::BlendFactor_D3D,
        Maxwell::Blend::Factor::OneMinusBlendFactor_D3D,
        Maxwell::Blend::Factor::BothSourceAlpha_D3D,
        Maxwell::Blend::Factor::OneMinusBothSourceAlpha_D3D,
    };
    ASSERT(packed < LUT.size());
    return LUT[packed];
}

static bool IsSecondSourceFactor(Maxwell::Blend::Factor factor) {
    using Factor = Maxwell::Blend::Factor;
    switch (factor) {
    case Factor::Source1Color_D3D:
    case Factor::OneMinusSource1Color_D3D:
    case Factor::Source1Alpha_D3D:
    case Factor::OneMinusSource1Alpha_D3D:
    case Factor::Source1Color_GL:
    case Factor::OneMinusSource1Color_GL:
    case Factor::Source1Alpha_GL:
    case Factor::OneMinusSource1Alpha_GL:
        return true;
    default:
        return false;
    }
}

bool UsesDualSourceBlend(const Maxwell& regs) noexcept {
    const Tegra::RenderTargetFormat format = regs.rt[0].format;
    if (!regs.blend.enable[0] || format == Tegra::RenderTargetFormat::NONE ||
        VideoCore::Surface::IsPixelFormatInteger(
            VideoCore::Surface::PixelFormatFromRenderTargetFormat(format))) {
        return false;
    }
    const auto uses_second_source = [&](const auto& blend) {
        return IsSecondSourceFactor(blend.color_source) || IsSecondSourceFactor(blend.color_dest) ||
               IsSecondSourceFactor(blend.alpha_source) || IsSecondSourceFactor(blend.alpha_dest);
    };
    return regs.blend_per_target_enabled ? uses_second_source(regs.blend_per_target[0])
                                         : uses_second_source(regs.blend);
}

} // namespace RegisterNumbers

namespace {
using namespace RegisterNumbers;

constexpr size_t POINT = 0;
constexpr size_t LINE = 1;
constexpr size_t POLYGON = 2;
constexpr std::array POLYGON_OFFSET_ENABLE_LUT = {
    POINT,   // Points
    LINE,    // Lines
    LINE,    // LineLoop
    LINE,    // LineStrip
    POLYGON, // Triangles
    POLYGON, // TriangleStrip
    POLYGON, // TriangleFan
    POLYGON, // Quads
    POLYGON, // QuadStrip
    POLYGON, // Polygon
    LINE,    // LinesAdjacency
    LINE,    // LineStripAdjacency
    POLYGON, // TrianglesAdjacency
    POLYGON, // TriangleStripAdjacency
    POLYGON, // Patches
};

void RefreshXfbState(VideoCommon::TransformFeedbackState& state, const Maxwell& regs) {
    std::ranges::transform(regs.transform_feedback.controls, state.layouts.begin(),
                           [](const auto& layout) {
                               return VideoCommon::TransformFeedbackState::Layout{
                                   .stream = layout.stream,
                                   .varying_count = layout.varying_count,
                                   .stride = layout.stride,
                               };
                           });
    static_assert(sizeof(state.varyings) == sizeof(regs.stream_out_layout));
    std::memcpy(&state.varyings, &regs.stream_out_layout, sizeof(state.varyings));
}

void RefreshAttachment(FixedPipelineState::BlendingAttachment& attachment, const Maxwell& regs,
                       size_t index) {
    const Maxwell::ColorMask& mask = regs.color_mask[regs.color_mask_common ? 0 : index];

    attachment.raw = 0;
    attachment.mask_r.Assign(mask.R);
    attachment.mask_g.Assign(mask.G);
    attachment.mask_b.Assign(mask.B);
    attachment.mask_a.Assign(mask.A);

    if (!regs.blend.enable[index]) {
        return;
    }

    const auto setup_blend = [&]<typename T>(const T& src) {
        attachment.equation_rgb.Assign(PackBlendEquation(src.color_op));
        attachment.equation_a.Assign(PackBlendEquation(src.alpha_op));
        attachment.factor_source_rgb.Assign(PackBlendFactor(src.color_source));
        attachment.factor_dest_rgb.Assign(PackBlendFactor(src.color_dest));
        attachment.factor_source_a.Assign(PackBlendFactor(src.alpha_source));
        attachment.factor_dest_a.Assign(PackBlendFactor(src.alpha_dest));
        attachment.enable.Assign(1);
    };

    if (!regs.blend_per_target_enabled) {
        setup_blend(regs.blend);
        return;
    }
    setup_blend(regs.blend_per_target[index]);
}

void RefreshDynamicState(FixedPipelineState::DynamicState& state, const Maxwell& regs) {
    uint32_t packed_front_face = PackFrontFace(regs.gl_front_face);
    if (regs.window_origin.flip_y != 0) {
        // Flip front face
        packed_front_face = 1 - packed_front_face;
    }

    state.front.action_stencil_fail.Assign(PackStencilOp(regs.stencil_front_op.fail));
    state.front.action_depth_fail.Assign(PackStencilOp(regs.stencil_front_op.zfail));
    state.front.action_depth_pass.Assign(PackStencilOp(regs.stencil_front_op.zpass));
    state.front.test_func.Assign(PackComparisonOp(regs.stencil_front_op.func));
    if (regs.stencil_two_side_enable) {
        state.back.action_stencil_fail.Assign(PackStencilOp(regs.stencil_back_op.fail));
        state.back.action_depth_fail.Assign(PackStencilOp(regs.stencil_back_op.zfail));
        state.back.action_depth_pass.Assign(PackStencilOp(regs.stencil_back_op.zpass));
        state.back.test_func.Assign(PackComparisonOp(regs.stencil_back_op.func));
    } else {
        state.back.action_stencil_fail.Assign(state.front.action_stencil_fail);
        state.back.action_depth_fail.Assign(state.front.action_depth_fail);
        state.back.action_depth_pass.Assign(state.front.action_depth_pass);
        state.back.test_func.Assign(state.front.test_func);
    }
    state.stencil_enable.Assign(regs.stencil_enable);
    state.depth_write_enable.Assign(regs.depth_write_enabled);
    state.depth_bounds_enable.Assign(regs.depth_bounds_enable);
    state.depth_test_enable.Assign(regs.depth_test_enable);
    state.front_face.Assign(packed_front_face);
    state.depth_test_func.Assign(PackComparisonOp(regs.depth_test_func));
    state.cull_face.Assign(PackCullFace(regs.gl_cull_face));
    state.cull_enable.Assign(regs.gl_cull_test_enabled != 0 ? 1 : 0);
}

void RefreshDynamicState2(FixedPipelineState::DynamicState& state, const Maxwell& regs,
                          IR::Topology topology, bool base_features_supported) {
    state.logic_op.Assign(PackLogicOp(regs.logic_op.op));

    if (base_features_supported) {
        return;
    }

    const std::array enabled_lut{
        regs.polygon_offset_point_enable,
        regs.polygon_offset_line_enable,
        regs.polygon_offset_fill_enable,
    };
    const uint32_t topology_index = static_cast<uint32_t>(topology);

    state.rasterize_enable.Assign(regs.rasterize_enable != 0 ? 1 : 0);
    state.primitive_restart_enable.Assign(regs.primitive_restart.enabled != 0 ? 1 : 0);
    state.depth_bias_enable.Assign(enabled_lut[POLYGON_OFFSET_ENABLE_LUT[topology_index]] != 0 ? 1
                                                                                               : 0);
}

void RefreshDynamicState3(FixedPipelineState::DynamicState& state, const Maxwell& regs) {
    state.logic_op_enable.Assign(regs.logic_op.enable != 0 ? 1 : 0);
    state.depth_clamp_disabled.Assign(regs.viewport_clip_control.geometry_clip ==
                                          Maxwell::ViewportClipControl::GeometryClip::Passthrough ||
                                      regs.viewport_clip_control.geometry_clip ==
                                          Maxwell::ViewportClipControl::GeometryClip::FrustumXYZ ||
                                      regs.viewport_clip_control.geometry_clip ==
                                          Maxwell::ViewportClipControl::GeometryClip::FrustumZ);
}

} // Anonymous namespace

void RefreshFromRegisters(FixedPipelineState& state, const Maxwell& regs, IR::Topology topology,
                          IR::DrawParameterSource source, const DynamicFeatures& features,
                          FixedPipelineState::RefreshFlags& dirty) {
    state.raw1 = 0;
    state.extended_dynamic_state.Assign(features.has_extended_dynamic_state ? 1 : 0);
    state.extended_dynamic_state_2.Assign(features.has_extended_dynamic_state_2 ? 1 : 0);
    state.extended_dynamic_state_2_extra.Assign(features.has_extended_dynamic_state_2_extra ? 1
                                                                                            : 0);
    state.extended_dynamic_state_3_blend.Assign(features.has_extended_dynamic_state_3_blend ? 1
                                                                                            : 0);
    state.extended_dynamic_state_3_enables.Assign(
        features.has_extended_dynamic_state_3_enables ? 1 : 0);
    state.dynamic_vertex_input.Assign(features.has_dynamic_vertex_input ? 1 : 0);
    state.xfb_enabled.Assign(regs.transform_feedback_enabled != 0);
    state.ndc_minus_one_to_one.Assign(regs.depth_mode == Maxwell::DepthMode::MinusOneToOne ? 1 : 0);
    state.polygon_mode.Assign(PackPolygonMode(regs.polygon_mode_front));
    state.tessellation_primitive.Assign(
        static_cast<uint32_t>(regs.tessellation.params.domain_type.Value()));
    state.tessellation_spacing.Assign(
        static_cast<uint32_t>(regs.tessellation.params.spacing.Value()));
    state.tessellation_clockwise.Assign(regs.tessellation.params.output_primitives.Value() ==
                                        Maxwell::Tessellation::OutputPrimitives::Triangles_CW);
    state.patch_control_points_minus_one.Assign(regs.patch_vertices - 1);
    state.SetTopology(topology);
    const bool tir_raster = regs.tir_mode == Maxwell::TIRMode::RasterNTargetM &&
                            regs.anti_alias_raster != Maxwell::AntiAliasRaster::Mode1x1;
    // Only depth takes the raster sample count; without depth or with multisampled colors the
    // framebuffer has no resolve, so the pipeline keeps the color sample count.
    const bool tir_resolve = tir_raster && regs.zeta_enable != 0 &&
                             regs.anti_alias_samples_mode == Tegra::Texture::MsaaMode::Msaa1x1;
    state.msaa_mode.Assign(tir_resolve
                               ? static_cast<Tegra::Texture::MsaaMode>(regs.anti_alias_raster)
                               : regs.anti_alias_samples_mode);

    const bool cached_dual_source_blend = state.dual_source_blend != 0;
    state.raw2 = 0;
    state.tir_resolve_color.Assign(tir_resolve ? 1 : 0);
    state.dual_source_blend.Assign(cached_dual_source_blend);
    state.vertex_stride_workaround.Assign(
        features.has_vertex_stride_workaround && !features.has_dynamic_vertex_input ? 1 : 0);

    const Maxwell::ComparisonOp test_func =
        regs.alpha_test_enabled != 0 ? regs.alpha_test_func : Maxwell::ComparisonOp::Always_GL;
    state.alpha_test_func.Assign(PackComparisonOp(test_func));
    state.early_z.Assign(regs.mandated_early_z != 0 ? 1 : 0);
    state.depth_enabled.Assign(regs.zeta_enable != 0 ? 1 : 0);
    state.depth_format.Assign(static_cast<uint32_t>(regs.zeta.format));
    state.y_negate.Assign(regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft ? 1
                                                                                            : 0);
    state.provoking_vertex_last.Assign(regs.provoking_vertex == Maxwell::ProvokingVertex::Last ? 1
                                                                                               : 0);
    state.conservative_raster_enable.Assign(regs.conservative_raster_enable != 0 ? 1 : 0);
    state.smooth_lines.Assign(regs.line_anti_alias_enable != 0 ? 1 : 0);
    state.alpha_to_coverage_enabled.Assign(
        regs.anti_alias_alpha_control.alpha_to_coverage != 0 ? 1 : 0);
    state.alpha_to_one_enabled.Assign(regs.anti_alias_alpha_control.alpha_to_one != 0 ? 1 : 0);
    state.alpha_to_coverage_dither.Assign(regs.anti_alias_alpha_control.alpha_to_coverage != 0 &&
                                                  regs.alpha_to_coverage_dither ==
                                                      Maxwell::AlphaToCoverageDither::Footprint_2x2
                                              ? 1
                                              : 0);
    state.app_stage.Assign(source);

    bool color_formats_changed = false;
    for (size_t i = 0; i < regs.rt.size(); ++i) {
        const bool active = i < regs.rt_control.count && regs.rt[i].Address() != 0;
        const uint8_t format =
            static_cast<uint8_t>(active ? regs.rt[i].format : Tegra::RenderTargetFormat::NONE);
        color_formats_changed |= state.color_formats[i] != format;
        state.color_formats[i] = format;
    }
    if (state.extended_dynamic_state_3_blend && color_formats_changed) {
        // The dynamic blend enable depends on the render target formats.
        dirty.blending = true;
        dirty.blend_enable = true;
    }
    state.alpha_test_ref = Common::BitCast<uint32_t>(regs.alpha_test_ref);
    state.point_size = Common::BitCast<uint32_t>(regs.point_size);
    state.NormalizeInactiveFields();

    if (dirty.vertex_input) {
        if (features.has_dynamic_vertex_input) {
            // Dirty flag will be reset by the command buffer update
            static constexpr std::array LUT{
                0u, // Invalid
                1u, // SignedNorm
                1u, // UnsignedNorm
                2u, // SignedInt
                3u, // UnsignedInt
                1u, // UnsignedScaled
                1u, // SignedScaled
                1u, // Float
            };
            const std::array<Maxwell::VertexAttribute, Maxwell::NumVertexAttributes>& attrs =
                regs.vertex_attrib_format;
            state.attribute_types = 0;
            for (size_t i = 0; i < Maxwell::NumVertexAttributes; ++i) {
                const uint32_t mask = attrs[i].constant != 0 ? 0 : 3;
                const uint32_t type = LUT[static_cast<size_t>(attrs[i].type.Value())];
                state.attribute_types |= static_cast<uint64_t>(type & mask) << (i * 2);
            }
        } else {
            dirty.vertex_input = false;
            uint32_t read_streams = 0;
            for (size_t index = 0; index < Maxwell::NumVertexAttributes; ++index) {
                const Maxwell::VertexAttribute& input = regs.vertex_attrib_format[index];
                FixedPipelineState::VertexAttribute& attribute = state.attributes[index];
                attribute.raw = 0;
                // Constant attributes are delivered through current attribute values,
                // not through a VkVertexInputAttributeDescription. Their stale format,
                // stream and offset must not distinguish otherwise identical PSOs.
                if (input.constant) {
                    continue;
                }
                attribute.enabled.Assign(1);
                attribute.buffer.Assign(input.buffer);
                attribute.offset.Assign(input.offset);
                attribute.type.Assign(static_cast<uint32_t>(input.type.Value()));
                attribute.size.Assign(static_cast<uint32_t>(input.size.Value()));
                attribute.bgra.Assign(input.bgra);
                read_streams |= 1U << input.buffer;
            }
            // The step rate of a stream no attribute reads does not change the draw, so it is
            // left out of the key instead of building another pipeline for it.
            state.enabled_divisors = 0;
            for (size_t index = 0; index < Maxwell::NumVertexArrays; ++index) {
                const bool is_enabled = ((read_streams >> index) & 1) != 0 &&
                                        regs.vertex_stream_instances.IsInstancingEnabled(index);
                state.binding_divisors[index] =
                    is_enabled ? regs.vertex_streams[index].frequency : 0;
                state.enabled_divisors |= (is_enabled ? uint64_t{1} : 0) << index;
            }
        }
    }
    if (dirty.viewport_swizzles) {
        dirty.viewport_swizzles = false;
        const std::array<Maxwell::ViewportTransform, Maxwell::NumViewports>& transform =
            regs.viewport_transform;
        std::ranges::transform(
            transform, state.viewport_swizzles.begin(),
            [](const auto& viewport) { return static_cast<uint16_t>(viewport.swizzle.raw); });
    }
    state.dynamic_state.raw1 = 0;
    state.dynamic_state.raw2 = 0;
    if (!state.extended_dynamic_state) {
        RefreshDynamicState(state.dynamic_state, regs);
        std::ranges::transform(
            regs.vertex_streams, state.vertex_strides.begin(),
            [](const auto& array) { return static_cast<uint16_t>(array.stride.Value()); });
    } else if (state.vertex_stride_workaround) {
        // Strides stay dynamic, but they select the vertex attribute formats. Disabled streams
        // are zeroed so their stale strides do not create redundant pipelines.
        std::ranges::transform(
            regs.vertex_streams, state.vertex_strides.begin(), [](const auto& array) {
                return static_cast<uint16_t>(array.enable != 0 ? array.stride.Value() : 0);
            });
    }
    if (!state.extended_dynamic_state_2_extra) {
        RefreshDynamicState2(state.dynamic_state, regs, topology, state.extended_dynamic_state_2);
    }
    if (!state.extended_dynamic_state_3_blend) {
        if (dirty.blending) {
            dirty.blending = false;
            for (size_t index = 0; index < state.attachments.size(); ++index) {
                RefreshAttachment(state.attachments[index], regs, index);
            }
        }
    }
    if (!state.extended_dynamic_state_3_enables) {
        RefreshDynamicState3(state.dynamic_state, regs);
    }
    // The shader output interface is static even when the blend equation is dynamic.
    // Only this mode belongs in the key; ordinary blend factors remain dynamic.
    if (!state.extended_dynamic_state_3_blend || color_formats_changed || dirty.blending ||
        dirty.blend_enable) {
        state.dual_source_blend.Assign(UsesDualSourceBlend(regs));
    }
    if (state.xfb_enabled) {
        RefreshXfbState(state.xfb_state, regs);
    }
}

GuestPipelineState CaptureRegisters(const Maxwell& regs, IR::Topology topology,
                                    IR::DrawParameterSource source) {
    GuestPipelineState result;
    FixedPipelineState::RefreshFlags dirty{true, true, true, true};
    RefreshFromRegisters(result.complete, regs, topology, source, DynamicFeatures{}, dirty);
    for (size_t index = 0; index < regs.vertex_streams.size(); ++index) {
        if (regs.vertex_streams[index].enable != 0) {
            result.enabled_vertex_streams |= 1U << index;
        }
    }
    return result;
}

} // namespace VideoCommon
