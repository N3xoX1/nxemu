// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstring>

#include "yuzu_shader_recompiler/runtime_info.h"
#include "yuzu_video_core/guest_pipeline_registers.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/renderer_metal/ir_to_mtl.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_verify.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_util.h"
#include "yuzu_video_core/renderer_vulkan/ir_to_vk.h"
#include "yuzu_video_core/surface.h"

namespace Metal {
namespace {

using Maxwell = FromRegisters::Maxwell;
namespace IrToVK = Vulkan::IrToVK;
namespace RegisterNumbers = VideoCommon::RegisterNumbers;

// The numbers of a pipeline key come from the registers without the blocks, and most of Vulkan's
// are the ones of Metal

static_assert(int{VK_COMPARE_OP_NEVER} == int{MTL::CompareFunctionNever} &&
              int{VK_COMPARE_OP_LESS} == int{MTL::CompareFunctionLess} &&
              int{VK_COMPARE_OP_EQUAL} == int{MTL::CompareFunctionEqual} &&
              int{VK_COMPARE_OP_LESS_OR_EQUAL} == int{MTL::CompareFunctionLessEqual} &&
              int{VK_COMPARE_OP_GREATER} == int{MTL::CompareFunctionGreater} &&
              int{VK_COMPARE_OP_NOT_EQUAL} == int{MTL::CompareFunctionNotEqual} &&
              int{VK_COMPARE_OP_GREATER_OR_EQUAL} == int{MTL::CompareFunctionGreaterEqual} &&
              int{VK_COMPARE_OP_ALWAYS} == int{MTL::CompareFunctionAlways});
MTL::CompareFunction CompareOp(Maxwell::ComparisonOp op) {
    return static_cast<MTL::CompareFunction>(IrToVK::CompareOp(static_cast<IR::CompareOp>(RegisterNumbers::PackComparisonOp(op))));
}

static_assert(int{VK_STENCIL_OP_KEEP} == int{MTL::StencilOperationKeep} &&
              int{VK_STENCIL_OP_ZERO} == int{MTL::StencilOperationZero} &&
              int{VK_STENCIL_OP_REPLACE} == int{MTL::StencilOperationReplace} &&
              int{VK_STENCIL_OP_INCREMENT_AND_CLAMP} == int{MTL::StencilOperationIncrementClamp} &&
              int{VK_STENCIL_OP_DECREMENT_AND_CLAMP} == int{MTL::StencilOperationDecrementClamp} &&
              int{VK_STENCIL_OP_INVERT} == int{MTL::StencilOperationInvert} &&
              int{VK_STENCIL_OP_INCREMENT_AND_WRAP} == int{MTL::StencilOperationIncrementWrap} &&
              int{VK_STENCIL_OP_DECREMENT_AND_WRAP} == int{MTL::StencilOperationDecrementWrap});
MTL::StencilOperation StencilOp(Maxwell::StencilOp::Op op) {
    return static_cast<MTL::StencilOperation>(IrToVK::StencilOp(static_cast<IR::StencilOp>(RegisterNumbers::PackStencilOp(op))));
}

static_assert(int{VK_BLEND_OP_ADD} == int{MTL::BlendOperationAdd} &&
              int{VK_BLEND_OP_SUBTRACT} == int{MTL::BlendOperationSubtract} &&
              int{VK_BLEND_OP_REVERSE_SUBTRACT} == int{MTL::BlendOperationReverseSubtract} &&
              int{VK_BLEND_OP_MIN} == int{MTL::BlendOperationMin} &&
              int{VK_BLEND_OP_MAX} == int{MTL::BlendOperationMax});
MTL::BlendOperation BlendOp(Maxwell::Blend::Equation equation) {
    return static_cast<MTL::BlendOperation>(IrToVK::BlendOp(static_cast<IR::BlendOp>(RegisterNumbers::PackBlendEquation(equation))));
}

MTL::BlendFactor BlendFactor(Maxwell::Blend::Factor factor) {
    switch (IrToVK::BlendFactor(static_cast<IR::BlendFactor>(RegisterNumbers::PackBlendFactor(factor)))) {
    case VK_BLEND_FACTOR_ZERO:
        return MTL::BlendFactorZero;
    case VK_BLEND_FACTOR_ONE:
        return MTL::BlendFactorOne;
    case VK_BLEND_FACTOR_SRC_COLOR:
        return MTL::BlendFactorSourceColor;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
        return MTL::BlendFactorOneMinusSourceColor;
    case VK_BLEND_FACTOR_DST_COLOR:
        return MTL::BlendFactorDestinationColor;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
        return MTL::BlendFactorOneMinusDestinationColor;
    case VK_BLEND_FACTOR_SRC_ALPHA:
        return MTL::BlendFactorSourceAlpha;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
        return MTL::BlendFactorOneMinusSourceAlpha;
    case VK_BLEND_FACTOR_DST_ALPHA:
        return MTL::BlendFactorDestinationAlpha;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
        return MTL::BlendFactorOneMinusDestinationAlpha;
    case VK_BLEND_FACTOR_CONSTANT_COLOR:
        return MTL::BlendFactorBlendColor;
    case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
        return MTL::BlendFactorOneMinusBlendColor;
    case VK_BLEND_FACTOR_CONSTANT_ALPHA:
        return MTL::BlendFactorBlendAlpha;
    case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
        return MTL::BlendFactorOneMinusBlendAlpha;
    case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE:
        return MTL::BlendFactorSourceAlphaSaturated;
    case VK_BLEND_FACTOR_SRC1_COLOR:
        return MTL::BlendFactorSource1Color;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:
        return MTL::BlendFactorOneMinusSource1Color;
    case VK_BLEND_FACTOR_SRC1_ALPHA:
        return MTL::BlendFactorSource1Alpha;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:
        return MTL::BlendFactorOneMinusSource1Alpha;
    default:
        return MTL::BlendFactorZero;
    }
}

bool ReadsSecondSource(MTL::BlendFactor factor) {
    return factor == MTL::BlendFactorSource1Color ||
           factor == MTL::BlendFactorOneMinusSource1Color ||
           factor == MTL::BlendFactorSource1Alpha || factor == MTL::BlendFactorOneMinusSource1Alpha;
}

bool IsLowerLeft(const Maxwell& regs) {
    return regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft;
}

bool IsD24(const Maxwell& regs) {
    return regs.zeta_enable != 0 && (regs.zeta.format == Tegra::DepthFormat::Z24_UNORM_S8_UINT ||
                                     regs.zeta.format == Tegra::DepthFormat::X8Z24_UNORM ||
                                     regs.zeta.format == Tegra::DepthFormat::S8Z24_UNORM ||
                                     regs.zeta.format == Tegra::DepthFormat::V8Z24_UNORM);
}

bool IsPolygon(Maxwell::PrimitiveTopology topology) {
    using Topology = Maxwell::PrimitiveTopology;
    return topology != Topology::Points && topology != Topology::Lines &&
           topology != Topology::LineLoop && topology != Topology::LineStrip;
}

Shader::AttributeType AttributeType(const Maxwell::VertexAttribute& attribute) {
    using Type = Maxwell::VertexAttribute::Type;
    if (attribute.constant != 0) {
        return Shader::AttributeType::Disabled;
    }
    switch (attribute.type) {
    case Type::UInt:
        return Shader::AttributeType::UnsignedInt;
    case Type::SInt:
        return Shader::AttributeType::SignedInt;
    case Type::UScaled:
        return Shader::AttributeType::UnsignedScaled;
    case Type::SScaled:
        return Shader::AttributeType::SignedScaled;
    default:
        return Shader::AttributeType::Float;
    }
}

/// The GPU IR keeps the numbers of the registers here, see maxwell_lowering.cpp
MTL::VertexFormat VertexFormat(const Maxwell::VertexAttribute& attribute) {
    return IrToMTL::VertexFormat(static_cast<IR::VertexLayout>(attribute.size.Value()),
                                 static_cast<IR::VertexNumeric>(attribute.type.Value()),
                                 attribute.bgra != 0);
}

void SetVertexInput(FixedPipelineState& state, const Maxwell& regs) {
    constexpr uint32_t LAST_BINDING =
        BindingMap::MAX_VERTEX_BUFFER_SLOT - BindingMap::VERTEX_BUFFER_BASE;
    std::bitset<Maxwell::NumVertexArrays> taken;
    for (const Maxwell::VertexAttribute& attribute : regs.vertex_attrib_format) {
        if (attribute.constant == 0 && VertexFormat(attribute) != MTL::VertexFormatInvalid) {
            taken.set(attribute.buffer);
        }
    }
    // Attributes without a stream read the highest one that is free
    uint32_t constant_binding = LAST_BINDING;
    while (constant_binding > 0 &&
           (taken[constant_binding] ||
            IsCaptureReservedBufferSlot(BindingMap::VERTEX_BUFFER_BASE + constant_binding))) {
        --constant_binding;
    }
    state.constant_binding = static_cast<uint8_t>(constant_binding);

    for (size_t index = 0; index < Maxwell::NumVertexAttributes; ++index) {
        const Maxwell::VertexAttribute& attribute = regs.vertex_attrib_format[index];
        const bool is_constant = attribute.constant != 0;
        const MTL::VertexFormat format =
            is_constant ? MTL::VertexFormatFloat4 : VertexFormat(attribute);
        const uint32_t binding = is_constant ? constant_binding : uint32_t{attribute.buffer};
        state.attribute_types[index] = static_cast<uint8_t>(AttributeType(attribute));
        if (format == MTL::VertexFormatInvalid || binding > LAST_BINDING) {
            continue;
        }
        state.attributes[index] = {
            .buffer_index = binding,
            .offset = is_constant ? 0 : uint32_t{attribute.offset},
            .format = format,
        };
        state.bindings[binding].enabled = true;
        state.uses_constant_attributes |= is_constant;
    }
    for (uint32_t index = 0; index < Maxwell::NumVertexArrays; ++index) {
        FixedPipelineState::VertexBinding& binding = state.bindings[index];
        if (!binding.enabled || (state.uses_constant_attributes && index == constant_binding)) {
            continue;
        }
        binding.stride = regs.vertex_streams[index].stride;
        binding.instanced = regs.vertex_stream_instances.IsInstancingEnabled(index);
        binding.divisor = binding.instanced ? regs.vertex_streams[index].frequency : 0;
    }
}

void SetColorAttachment(FixedPipelineState& state, const Maxwell& regs, uint32_t index) {
    const Tegra::RenderTargetFormat format = regs.rt[index].format;
    if (format != Tegra::RenderTargetFormat::NONE) {
        const VideoCore::Surface::PixelFormat pixel_format =
            VideoCore::Surface::PixelFormatFromRenderTargetFormat(format);
        if (VideoCore::Surface::IsPixelFormatInteger(pixel_format)) {
            state.color_output_types[index] =
                static_cast<uint8_t>(VideoCore::Surface::IsPixelFormatSignedInteger(pixel_format)
                                    ? Shader::AttributeType::SignedInt
                                    : Shader::AttributeType::UnsignedInt);
        }
    }
    const bool is_integer = state.color_output_types[index] != 0;

    FixedPipelineState::ColorAttachment target{};
    target.blend_enable = !is_integer && regs.blend.enable[index] != 0;
    const auto set_blend = [&target](const auto& blend) {
        target.src_rgb = BlendFactor(blend.color_source);
        target.dst_rgb = BlendFactor(blend.color_dest);
        target.rgb_op = BlendOp(blend.color_op);
        target.src_alpha = BlendFactor(blend.alpha_source);
        target.dst_alpha = BlendFactor(blend.alpha_dest);
        target.alpha_op = BlendOp(blend.alpha_op);
    };
    if (target.blend_enable) {
        if (regs.blend_per_target_enabled != 0) {
            set_blend(regs.blend_per_target[index]);
        } else {
            set_blend(regs.blend);
        }
    }
    if (index == 0 && format != Tegra::RenderTargetFormat::NONE && target.blend_enable) {
        state.dual_source_blend =
            ReadsSecondSource(target.src_rgb) || ReadsSecondSource(target.dst_rgb) ||
            ReadsSecondSource(target.src_alpha) || ReadsSecondSource(target.dst_alpha);
    }
    if (index >= state.num_color_attachments) {
        return;
    }
    const Maxwell::ColorMask& mask = regs.color_mask[regs.color_mask_common != 0 ? 0 : index];
    target.format = state.color_attachments[index].format;
    target.write_mask = (mask.R != 0 ? MTL::ColorWriteMaskRed : MTL::ColorWriteMaskNone) |
                        (mask.G != 0 ? MTL::ColorWriteMaskGreen : MTL::ColorWriteMaskNone) |
                        (mask.B != 0 ? MTL::ColorWriteMaskBlue : MTL::ColorWriteMaskNone) |
                        (mask.A != 0 ? MTL::ColorWriteMaskAlpha : MTL::ColorWriteMaskNone);
    state.color_attachments[index] = target;
}

MTL::ScissorRect MakeScissor(float min_x, float min_y, float max_x, float max_y,
                             const ViewportTarget& target) {
    const auto edge = [&target](float value, int64_t first, int64_t last) {
        return std::clamp(static_cast<int64_t>(value * target.scale), first, last);
    };
    const int64_t left = edge(min_x, 0, target.width);
    const int64_t top = edge(min_y, 0, target.height);
    return MTL::ScissorRect{
        .x = static_cast<NS::UInteger>(left),
        .y = static_cast<NS::UInteger>(top),
        .width = static_cast<NS::UInteger>(edge(max_x, left, target.width) - left),
        .height = static_cast<NS::UInteger>(edge(max_y, top, target.height) - top),
    };
}

/// Without the viewport transform, shaders output pixels of the surface clip
void SetSurfaceClip(const Maxwell& regs, const ViewportTarget& target, MTL::Viewport& viewport,
                    MTL::ScissorRect& scissor) {
    const float x = static_cast<float>(regs.surface_clip.x);
    const float y = static_cast<float>(regs.surface_clip.y);
    const float width = std::max(static_cast<float>(regs.surface_clip.width), 1.0f);
    const float height = std::max(static_cast<float>(regs.surface_clip.height), 1.0f);
    const bool empty = regs.surface_clip.height == 0;
    // Metal counts clip space rows from the bottom
    const bool from_bottom = !IsLowerLeft(regs) || empty;
    viewport = MTL::Viewport{
        .originX = x * target.scale,
        .originY = y * target.scale + (from_bottom ? height * target.scale : 0.0),
        .width = width * target.scale,
        .height = (from_bottom ? -1.0 : 1.0) * (height * target.scale),
        .znear = 0.0,
        .zfar = 1.0,
    };
    scissor = MakeScissor(x, y, x + width, y + height, target);
}

void SetTransform(const Maxwell& regs, size_t index, const ViewportTarget& target,
                  MTL::Viewport& viewport, MTL::ScissorRect& scissor) {
    const Maxwell::ViewportTransform& src = regs.viewport_transform[index];
    const float clip_height = static_cast<float>(regs.surface_clip.height);
    float x = src.translate_x - src.scale_x;
    float y = src.translate_y - src.scale_y;
    float height = src.scale_y * 2.0f;
    if (IsLowerLeft(regs)) {
        y = clip_height - y;
        height = -height;
    }
    const float near_scale = regs.depth_mode == Maxwell::DepthMode::MinusOneToOne ? 1.0f : 0.0f;
    const bool flipped = src.swizzle.y == Maxwell::ViewportSwizzle::NegativeY;
    const double top = y * target.scale;
    const double rows = height * target.scale;
    const double left = x * target.scale;
    const double columns = src.scale_x * 2.0f * target.scale;
    viewport = MTL::Viewport{
        .originX = columns < 0.0 ? left + columns : left,
        .originY = flipped ? (top + rows) - rows : top + rows,
        .width = columns < 0.0 ? -columns : columns,
        .height = flipped ? rows : -rows,
        .znear = std::clamp(src.translate_z - src.scale_z * near_scale + target.depth_offset, 0.0f,
                            1.0f),
        .zfar = std::clamp(src.translate_z + src.scale_z + target.depth_offset, 0.0f, 1.0f),
    };

    const Maxwell::ScissorTest& cut = regs.scissor_test[index];
    if (cut.enable == 0) {
        scissor = MTL::ScissorRect{0, 0, static_cast<NS::UInteger>(target.width),
                                   static_cast<NS::UInteger>(target.height)};
        return;
    }
    float min_y = static_cast<float>(cut.min_y);
    float max_y = static_cast<float>(cut.max_y);
    if (IsLowerLeft(regs)) {
        std::swap(min_y, max_y);
        min_y = clip_height - min_y;
        max_y = clip_height - max_y;
    }
    scissor =
        MakeScissor(static_cast<float>(cut.min_x), min_y, static_cast<float>(cut.max_x), max_y, target);
}

template <typename T>
bool SameBytes(const T& lhs, const T& rhs) {
    return std::memcmp(&lhs, &rhs, sizeof(T)) == 0;
}

/// The registers can hold a NaN: bit patterns are compared
bool SameViewports(const ViewportList& list, const ViewportList& registers) {
    for (size_t index = 0; index < ViewportList::MAX; ++index) {
        const size_t bound = index < list.count ? index : 0;
        if (!SameBytes(list.viewports[bound], registers.viewports[index]) ||
            !SameBytes(list.scissors[bound], registers.scissors[index])) {
            return false;
        }
    }
    return true;
}

void Report(IR::KindMask kinds) {
    for (; kinds != 0; kinds &= kinds - 1) {
        IR::ReportBackendMismatch(static_cast<IR::BlockKind>(std::countr_zero(kinds)));
    }
}

} // Anonymous namespace

namespace FromRegisters {

FixedPipelineState PipelineState(bool supports_d24s8, const Maxwell& regs,
                                 Maxwell::PrimitiveTopology topology, bool has_geometry_stage,
                                 const PipelineAttachments& attachments) {
    FixedPipelineState state{};
    const bool is_polygon = IsPolygon(topology);
    const bool is_point = topology == Maxwell::PrimitiveTopology::Points;
    state.topology_class = is_polygon ? MTL::PrimitiveTopologyClassTriangle
                           : is_point ? MTL::PrimitiveTopologyClassPoint
                                      : MTL::PrimitiveTopologyClassLine;
    state.topology = has_geometry_stage ? static_cast<uint8_t>(topology) : 0;
    state.ndc_minus_one_to_one = regs.depth_mode == Maxwell::DepthMode::MinusOneToOne;
    state.xfb_enabled = regs.transform_feedback_enabled != 0;
    if (topology == Maxwell::PrimitiveTopology::Patches) {
        const Maxwell::Tessellation::Parameters& params = regs.tessellation.params;
        state.tessellation_domain = static_cast<uint8_t>(params.domain_type.Value());
        state.tessellation_spacing = static_cast<uint8_t>(params.spacing.Value());
        state.tessellation_clockwise = params.output_primitives.Value() ==
                                       Maxwell::Tessellation::OutputPrimitives::Triangles_CW;
        state.patch_control_points = static_cast<uint8_t>(regs.patch_vertices);
    }
    state.point_size = has_geometry_stage || is_point ? std::bit_cast<uint32_t>(regs.point_size) : 0;
    state.alpha_to_coverage = regs.anti_alias_alpha_control.alpha_to_coverage != 0;
    state.alpha_to_coverage_dither =
        state.alpha_to_coverage &&
        regs.alpha_to_coverage_dither == Maxwell::AlphaToCoverageDither::Footprint_2x2;
    state.alpha_to_one = regs.anti_alias_alpha_control.alpha_to_one != 0;
    const bool culls_all =
        regs.gl_cull_test_enabled != 0 && regs.gl_cull_face == Maxwell::CullFace::FrontAndBack;
    state.rasterizer_discard =
        regs.rasterize_enable == 0 || (culls_all && (has_geometry_stage || is_polygon));

    const MTL::CompareFunction alpha_test =
        regs.alpha_test_enabled != 0 ? CompareOp(regs.alpha_test_func) : MTL::CompareFunctionAlways;
    state.alpha_test_func =
        static_cast<uint32_t>(Maxwell::ComparisonOp::Never_GL) + static_cast<uint32_t>(alpha_test);
    if (alpha_test != MTL::CompareFunctionAlways && alpha_test != MTL::CompareFunctionNever) {
        state.alpha_test_ref = std::bit_cast<uint32_t>(regs.alpha_test_ref);
    }

    state.guest_depth_d24 = !supports_d24s8 && IsD24(regs);
    state.depth_equal_readonly = regs.depth_test_enable != 0 && regs.depth_write_enabled == 0 &&
                                 CompareOp(regs.depth_test_func) == MTL::CompareFunctionEqual;
    if (state.guest_depth_d24 && state.depth_equal_readonly) {
        const MTL::Texture* const depth = attachments.depth_texture;
        state.d24_frag_depth_equal = depth == nullptr
                                         ? attachments.assume_readable_depth_2d
                                         : depth->textureType() == MTL::TextureType2D &&
                                               depth->sampleCount() == 1 &&
                                               (depth->usage() & MTL::TextureUsageShaderRead) != 0;
    }

    SetVertexInput(state, regs);

    state.num_color_attachments = attachments.num_color;
    state.sample_count = attachments.sample_count;
    for (uint32_t index = 0; index < MAX_COLOR_ATTACHMENTS; ++index) {
        if (index < attachments.num_color) {
            state.color_attachments[index].format = attachments.formats[index];
        }
        SetColorAttachment(state, regs, index);
    }
    return state;
}

Metal::RasterState RasterState(const Maxwell& regs) {
    using GeometryClip = Maxwell::ViewportClipControl::GeometryClip;
    const GeometryClip clip = regs.viewport_clip_control.geometry_clip;
    const bool clips = clip == GeometryClip::Passthrough || clip == GeometryClip::FrustumXYZ ||
                       clip == GeometryClip::FrustumZ;
    const bool clockwise =
        (regs.gl_front_face == Maxwell::FrontFace::ClockWise) != (regs.window_origin.flip_y != 0);
    Metal::RasterState state{
        .cull_mode = MTL::CullModeNone,
        .winding = clockwise ? MTL::WindingClockwise : MTL::WindingCounterClockwise,
        .depth_clip = clips ? MTL::DepthClipModeClip : MTL::DepthClipModeClamp,
        .fill_mode = regs.polygon_mode_front == Maxwell::PolygonMode::Fill
                         ? MTL::TriangleFillModeFill
                         : MTL::TriangleFillModeLines,
    };
    if (regs.gl_cull_test_enabled != 0) {
        switch (regs.gl_cull_face) {
        case Maxwell::CullFace::Back:
            state.cull_mode = MTL::CullModeBack;
            break;
        case Maxwell::CullFace::FrontAndBack: // the pipeline discards everything
            break;
        default:
            state.cull_mode = MTL::CullModeFront;
            break;
        }
    }
    return state;
}

Metal::DynamicState DynamicState(const Maxwell& regs, IR::Topology topology) {
    // Metal draws adjacency topologies as triangles when no geometry stage runs
    const bool is_line = topology == IR::Topology::Lines || topology == IR::Topology::LineLoop ||
                         topology == IR::Topology::LineStrip;
    const bool has_bias = topology == IR::Topology::Points ? regs.polygon_offset_point_enable != 0
                          : is_line                        ? regs.polygon_offset_line_enable != 0
                                                           : regs.polygon_offset_fill_enable != 0;
    Metal::DynamicState state{
        .stencil_front = regs.stencil_front_ref,
        .stencil_back =
            regs.stencil_two_side_enable != 0 ? regs.stencil_back_ref : regs.stencil_front_ref,
        .depth_bias = {},
        .blend_color = {regs.blend_color.r, regs.blend_color.g, regs.blend_color.b,
                        regs.blend_color.a},
    };
    if (has_bias) {
        // The register counts in half units
        state.depth_bias = {regs.depth_bias / 2.0f, regs.slope_scale_depth_bias,
                            regs.depth_bias_clamp};
    }
    return state;
}

Metal::DepthStencilState DepthStencilState(const Maxwell& regs, bool has_depth, bool has_stencil) {
    Metal::DepthStencilState state{};
    if (has_depth && regs.depth_test_enable != 0) {
        state.depth_compare = CompareOp(regs.depth_test_func);
        state.depth_write = regs.depth_write_enabled != 0;
    }
    if (!has_stencil || regs.stencil_enable == 0) {
        return state;
    }
    const auto face = [](const Maxwell::StencilOp& op, uint32_t compare_mask, uint32_t write_mask) {
        return Metal::DepthStencilState::StencilFace{
            .compare = CompareOp(op.func),
            .fail = StencilOp(op.fail),
            .depth_fail = StencilOp(op.zfail),
            .pass = StencilOp(op.zpass),
            .read_mask = compare_mask,
            .write_mask = write_mask,
        };
    };
    state.stencil_enable = true;
    state.front =
        face(regs.stencil_front_op, regs.stencil_front_func_mask, regs.stencil_front_mask);
    state.back =
        regs.stencil_two_side_enable != 0
            ? face(regs.stencil_back_op, regs.stencil_back_func_mask, regs.stencil_back_mask)
            : state.front;
    return state;
}

float D24CompareOffset(const Maxwell& regs) {
    if (!IsD24(regs) || regs.depth_test_enable == 0 || regs.depth_write_enabled != 0) {
        return 0.0f;
    }
    switch (CompareOp(regs.depth_test_func)) {
    case MTL::CompareFunctionGreaterEqual:
        return 1.0f / 16777215.0f;
    case MTL::CompareFunctionLessEqual:
        return -1.0f / 16777215.0f;
    default:
        return 0.0f;
    }
}

ViewportList Viewports(const Maxwell& regs, const ViewportTarget& target) {
    ViewportList list;
    list.count = static_cast<uint32_t>(ViewportList::MAX);
    for (size_t index = 0; index < ViewportList::MAX; ++index) {
        if (regs.viewport_scale_offset_enabled != 0) {
            SetTransform(regs, index, target, list.viewports[index], list.scissors[index]);
        } else {
            SetSurfaceClip(regs, target, list.viewports[index], list.scissors[index]);
        }
        list.any_scissor |= list.scissors[index].width != 0 && list.scissors[index].height != 0;
    }
    return list;
}

} // namespace FromRegisters

IR::KindMask ComparePipelineStates(const FixedPipelineState& state,
                                   const FixedPipelineState& registers) {
    if (state == registers) {
        return 0;
    }
    // Every field is copied over, so one that no kind claims still counts, as raster state
    FixedPipelineState rest = state;
    IR::KindMask kinds = 0;
    const auto check = [&](IR::BlockKind kind, auto... fields) {
        const auto take = [&](auto field) {
            if (!SameBytes(state.*field, registers.*field)) {
                kinds |= IR::KindBit(kind);
            }
            rest.*field = registers.*field;
        };
        (take(fields), ...);
    };
    using State = FixedPipelineState;
    check(IR::BlockKind::Targets, &State::color_output_types, &State::num_color_attachments,
          &State::sample_count, &State::guest_depth_d24);
    check(IR::BlockKind::Blend, &State::color_attachments, &State::dual_source_blend,
          &State::alpha_test_func, &State::alpha_test_ref);
    check(IR::BlockKind::DepthStencil, &State::depth_equal_readonly, &State::d24_frag_depth_equal);
    check(IR::BlockKind::VertexInput, &State::attributes, &State::attribute_types, &State::bindings,
          &State::constant_binding, &State::uses_constant_attributes);
    check(IR::BlockKind::TransformFeedback, &State::xfb_enabled);
    if (rest != registers) {
        kinds |= IR::KindBit(IR::BlockKind::Raster);
    }
    return kinds;
}

IR::KindMask CompareDrawState(const Maxwell& regs, const HostDrawState& state,
                              const HostDrawInputs& inputs) {
    IR::KindMask kinds = 0;
    const auto check = [&kinds](IR::BlockKind kind, bool same) {
        if (!same) {
            kinds |= IR::KindBit(kind);
        }
    };
    const DynamicState dynamic = FromRegisters::DynamicState(regs, inputs.topology);
    check(IR::BlockKind::Raster, state.raster == FromRegisters::RasterState(regs) &&
                                     SameBytes(state.dynamic.depth_bias, dynamic.depth_bias));
    check(IR::BlockKind::Blend, SameBytes(state.dynamic.blend_color, dynamic.blend_color));
    check(IR::BlockKind::DepthStencil, state.dynamic.stencil_front == dynamic.stencil_front &&
                                           state.dynamic.stencil_back == dynamic.stencil_back);
    if (inputs.only_vertex_writes) {
        return kinds; // no depth state, and a scissor of one pixel
    }
    check(IR::BlockKind::DepthStencil,
          state.depth_stencil ==
              FromRegisters::DepthStencilState(regs, inputs.has_depth, inputs.has_stencil));

    ViewportTarget target = inputs.viewport_target;
    target.depth_offset = inputs.needs_d24_offset ? FromRegisters::D24CompareOffset(regs) : 0.0f;
    check(IR::BlockKind::Viewports,
          SameViewports(state.viewports, FromRegisters::Viewports(regs, target)));
    return kinds;
}

void VerifyPipelineState(const FixedPipelineState& state, const FixedPipelineState& registers) {
    Report(ComparePipelineStates(state, registers));
}

void VerifyDrawState(const Maxwell& regs, const HostDrawState& state,
                     const HostDrawInputs& inputs) {
    Report(CompareDrawState(regs, state, inputs));
}

} // namespace Metal
