// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_guest_state.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include "common/bit_cast.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/guest_pipeline_registers.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/texture_cache/format_lookup_table.h"

namespace VideoCommon::ShaderProfile::GuestState
{
namespace
{
using VideoCommon::FixedPipelineState;
using VideoCommon::GuestPipelineState;
using Maxwell = Tegra::Engines::Maxwell3D::Regs;
using Source = VideoCommon::IR::DrawParameterSource;
static_assert(sizeof(Maxwell) == RegisterCount * sizeof(uint32_t));

struct ZeroedRegisters
{
    std::unique_ptr<Maxwell> regs = std::make_unique<Maxwell>();
    ZeroedRegisters() { std::memset(static_cast<void *>(regs.get()), 0, sizeof(Maxwell)); }
};
uint32_t & Word(Maxwell & regs, size_t index) { return regs.reg_array[index]; }

// The capture keeps a color format only for a slot within the target count that has an address.
// Give every formatted slot the simplest such pair when no count is set: the registers Write
// builds, and those of profiles saved before the capture checked the count and the address.
void CoverFormattedTargets(Maxwell & regs)
{
    if (regs.rt_control.count != 0) return;
    uint32_t count = 0;
    for (uint32_t i = 0; i < Maxwell::NumRenderTargets; ++i)
    {
        if (regs.rt[i].format == Tegra::RenderTargetFormat::NONE) continue;
        if (regs.rt[i].Address() == 0) regs.rt[i].address_low = 1;
        count = i + 1;
    }
    regs.rt_control.count.Assign(count);
}

// The registers RefreshFromRegisters reads, written so that they give `state` back.
// Each packed field takes one register value that packs to it; fields the
// packing derives from several registers take the simplest such combination.
bool Write(const GuestPipelineState & state, Maxwell & regs, uint32_t & topology, uint32_t & hint)
{
    const FixedPipelineState & s = state.complete;
    namespace Fixed = VideoCommon::RegisterNumbers;
    regs.transform_feedback_enabled = s.xfb_enabled;
    regs.depth_mode = s.ndc_minus_one_to_one ? Maxwell::DepthMode::MinusOneToOne : Maxwell::DepthMode::ZeroToOne;
    regs.polygon_mode_front = Fixed::UnpackPolygonMode(s.polygon_mode);
    regs.tessellation.params.domain_type.Assign(static_cast<Maxwell::Tessellation::DomainType>(s.tessellation_primitive.Value()));
    regs.tessellation.params.spacing.Assign(static_cast<Maxwell::Tessellation::Spacing>(s.tessellation_spacing.Value()));
    regs.tessellation.params.output_primitives.Assign(s.tessellation_clockwise ? Maxwell::Tessellation::OutputPrimitives::Triangles_CW
                                                                               : Maxwell::Tessellation::OutputPrimitives::Points);
    regs.patch_vertices = s.patch_control_points_minus_one + 1;
    topology = s.topology.Value();
    const Tegra::Texture::MsaaMode msaa = s.msaa_mode.Value();
    if (s.tir_resolve_color)
    {
        // Only depth takes the raster sample count: target-independent raster with depth, single-sample colors.
        regs.tir_mode = Maxwell::TIRMode::RasterNTargetM;
        regs.anti_alias_raster = static_cast<Maxwell::AntiAliasRaster>(msaa);
        regs.anti_alias_samples_mode = Tegra::Texture::MsaaMode::Msaa1x1;
    }
    else
        regs.anti_alias_samples_mode = msaa;
    const uint32_t func = s.alpha_test_func.Value();
    if (func != Fixed::PackComparisonOp(Maxwell::ComparisonOp::Always_GL))
    {
        regs.alpha_test_enabled = 1;
        regs.alpha_test_func = Fixed::UnpackComparisonOp(func);
    }
    regs.alpha_test_ref = Common::BitCast<float>(s.alpha_test_ref);
    regs.mandated_early_z = s.early_z;
    regs.zeta_enable = s.depth_enabled;
    regs.zeta.format = static_cast<Tegra::DepthFormat>(s.depth_format.Value());
    regs.window_origin.mode.Assign(s.y_negate ? Maxwell::WindowOrigin::Mode::LowerLeft : Maxwell::WindowOrigin::Mode::UpperLeft);
    regs.provoking_vertex = s.provoking_vertex_last ? Maxwell::ProvokingVertex::Last : Maxwell::ProvokingVertex::First;
    regs.conservative_raster_enable = s.conservative_raster_enable;
    regs.line_anti_alias_enable = s.smooth_lines;
    regs.anti_alias_alpha_control.alpha_to_coverage.Assign(s.alpha_to_coverage_enabled);
    regs.anti_alias_alpha_control.alpha_to_one.Assign(s.alpha_to_one_enabled);
    if (s.alpha_to_coverage_dither) regs.alpha_to_coverage_dither = Maxwell::AlphaToCoverageDither::Footprint_2x2;
    hint = static_cast<uint32_t>(s.app_stage.Value());
    for (size_t i = 0; i < regs.rt.size(); ++i)
        regs.rt[i].format = static_cast<Tegra::RenderTargetFormat>(s.color_formats[i]);
    CoverFormattedTargets(regs);
    regs.point_size = Common::BitCast<float>(s.point_size);
    // Vertex input: attributes not read are constant ones.
    for (size_t i = 0; i < Maxwell::NumVertexAttributes; ++i)
    {
        const FixedPipelineState::VertexAttribute & attribute = s.attributes[i];
        Maxwell::VertexAttribute & input = regs.vertex_attrib_format[i];
        if (!attribute.enabled)
        {
            if (attribute.raw != 0) return false;
            input.constant.Assign(1);
            continue;
        }
        input.buffer.Assign(attribute.buffer);
        input.offset.Assign(attribute.offset);
        input.type.Assign(static_cast<Maxwell::VertexAttribute::Type>(attribute.type.Value()));
        input.size.Assign(static_cast<Maxwell::VertexAttribute::Size>(attribute.size.Value()));
    }
    if (s.enabled_divisors >> Maxwell::NumVertexArrays) return false;
    for (size_t i = 0; i < Maxwell::NumVertexArrays; ++i)
    {
        Maxwell::VertexStream & stream = regs.vertex_streams[i];
        stream.stride.Assign(s.vertex_strides[i]);
        stream.enable.Assign((state.enabled_vertex_streams >> i) & 1);
        if ((s.enabled_divisors >> i) & 1)
        {
            regs.vertex_stream_instances.is_instanced[i] = 1;
            stream.frequency = s.binding_divisors[i];
        }
    }
    for (size_t i = 0; i < Maxwell::NumViewports; ++i)
        regs.viewport_transform[i].swizzle.raw = s.viewport_swizzles[i];
    // Fixed-function state; the front face is never flipped and the back stencil
    // face is separate only when it differs.
    const FixedPipelineState::DynamicState & d = s.dynamic_state;
    if (d.cull_face > 2) return false;
    regs.stencil_front_op.fail = Fixed::UnpackStencilOp(d.front.action_stencil_fail);
    regs.stencil_front_op.zfail = Fixed::UnpackStencilOp(d.front.action_depth_fail);
    regs.stencil_front_op.zpass = Fixed::UnpackStencilOp(d.front.action_depth_pass);
    regs.stencil_front_op.func = Fixed::UnpackComparisonOp(d.front.test_func);
    const uint32_t front = d.raw2 & 0xFFF, back = (d.raw2 >> 12) & 0xFFF;
    if (front != back)
    {
        regs.stencil_two_side_enable = 1;
        regs.stencil_back_op.fail = Fixed::UnpackStencilOp(d.back.action_stencil_fail);
        regs.stencil_back_op.zfail = Fixed::UnpackStencilOp(d.back.action_depth_fail);
        regs.stencil_back_op.zpass = Fixed::UnpackStencilOp(d.back.action_depth_pass);
        regs.stencil_back_op.func = Fixed::UnpackComparisonOp(d.back.test_func);
    }
    regs.stencil_enable = d.stencil_enable;
    regs.depth_write_enabled = d.depth_write_enable;
    regs.depth_bounds_enable = d.depth_bounds_enable;
    regs.depth_test_enable = d.depth_test_enable;
    regs.gl_front_face = Fixed::UnpackFrontFace(d.front_face);
    regs.depth_test_func = Fixed::UnpackComparisonOp(d.depth_test_func);
    regs.gl_cull_face = Fixed::UnpackCullFace(d.cull_face);
    regs.gl_cull_test_enabled = d.cull_enable;
    regs.logic_op.op = Fixed::UnpackLogicOp(d.logic_op);
    regs.logic_op.enable = d.logic_op_enable;
    regs.rasterize_enable = d.rasterize_enable;
    regs.primitive_restart.enabled = d.primitive_restart_enable;
    // Depth bias follows the offset enable of the topology's class: all three agree.
    regs.polygon_offset_point_enable = d.depth_bias_enable;
    regs.polygon_offset_line_enable = d.depth_bias_enable;
    regs.polygon_offset_fill_enable = d.depth_bias_enable;
    regs.viewport_clip_control.geometry_clip.Assign(d.depth_clamp_disabled ? Maxwell::ViewportClipControl::GeometryClip::Passthrough
                                                                           : Maxwell::ViewportClipControl::GeometryClip::WZero);
    // Blending: per-target state, each target with its own write mask.
    regs.blend_per_target_enabled = 1;
    for (size_t i = 0; i < Maxwell::NumRenderTargets; ++i)
    {
        const FixedPipelineState::BlendingAttachment & attachment = s.attachments[i];
        Maxwell::ColorMask & mask = regs.color_mask[i];
        mask.R.Assign(attachment.mask_r);
        mask.G.Assign(attachment.mask_g);
        mask.B.Assign(attachment.mask_b);
        mask.A.Assign(attachment.mask_a);
        if (!attachment.enable) continue;
        if (attachment.equation_rgb > 4 || attachment.equation_a > 4 || attachment.factor_source_rgb > 18 ||
            attachment.factor_dest_rgb > 18 || attachment.factor_source_a > 18 || attachment.factor_dest_a > 18)
            return false;
        regs.blend.enable[i] = 1;
        Maxwell::BlendPerTarget & blend = regs.blend_per_target[i];
        blend.color_op = Fixed::UnpackBlendEquation(attachment.equation_rgb);
        blend.alpha_op = Fixed::UnpackBlendEquation(attachment.equation_a);
        blend.color_source = Fixed::UnpackBlendFactor(attachment.factor_source_rgb);
        blend.color_dest = Fixed::UnpackBlendFactor(attachment.factor_dest_rgb);
        blend.alpha_source = Fixed::UnpackBlendFactor(attachment.factor_source_a);
        blend.alpha_dest = Fixed::UnpackBlendFactor(attachment.factor_dest_a);
    }
    if (s.xfb_enabled)
    {
        for (size_t i = 0; i < s.xfb_state.layouts.size(); ++i)
        {
            Maxwell::TransformFeedback::Control & control = regs.transform_feedback.controls[i];
            control.stream.Assign(s.xfb_state.layouts[i].stream);
            control.varying_count.Assign(s.xfb_state.layouts[i].varying_count);
            control.stride = s.xfb_state.layouts[i].stride;
        }
        std::memcpy(&regs.stream_out_layout, &s.xfb_state.varyings, sizeof(regs.stream_out_layout));
    }
    return true;
}
std::vector<uint32_t> Capture(const Maxwell & regs, uint32_t topology, uint32_t hint)
{
    return VideoCommon::CaptureRegisters(regs, static_cast<VideoCommon::IR::Topology>(topology), static_cast<Source>(hint)).Words();
}
uint32_t TicCode(Tegra::Texture::TextureType tic, bool normalized = true)
{
    return static_cast<uint32_t>(tic) | (normalized ? 16U : 0U);
}
} // namespace

std::optional<Registers> FromWords(std::span<const uint32_t> words)
{
    const std::optional<GuestPipelineState> state = GuestPipelineState::FromWords(words);
    if (!state || state->complete.Topology() > VideoCommon::IR::Topology::Patches) return std::nullopt;
    const std::vector<uint32_t> canonical = state->Words();
    ZeroedRegisters zeroed;
    uint32_t topology{}, hint{};
    if (!Write(*state, *zeroed.regs, topology, hint) || Capture(*zeroed.regs, topology, hint) != canonical) return std::nullopt;
    Registers result;
    for (uint32_t i = 0; i < RegisterCount; ++i)
        if (const uint32_t value = Word(*zeroed.regs, i)) result.emplace_back(i, value);
    if (topology) result.emplace_back(TopologyKey, topology);
    if (hint) result.emplace_back(EngineHintKey, hint);
    return result;
}

std::optional<std::vector<uint32_t>> ToWords(const Registers & registers)
{
    ZeroedRegisters zeroed;
    uint32_t topology{}, hint{};
    uint32_t previous{};
    for (size_t i = 0; i < registers.size(); ++i)
    {
        const auto [key, value] = registers[i];
        if ((i && key <= previous) || value == 0) return std::nullopt;
        previous = key;
        if (key < RegisterCount)
            Word(*zeroed.regs, key) = value;
        else if (key == TopologyKey && value <= static_cast<uint32_t>(Maxwell::PrimitiveTopology::Patches))
            topology = value;
        else if (key == EngineHintKey && value <= static_cast<uint32_t>(Source::Host))
            hint = value;
        else
            return std::nullopt;
    }
    // Registers outside the capture are ignored. Field values the capture
    // cannot represent leave words that FromWords refuses.
    CoverFormattedTargets(*zeroed.regs);
    std::vector<uint32_t> words = Capture(*zeroed.regs, topology, hint);
    const std::optional<GuestPipelineState> state = GuestPipelineState::FromWords(words);
    if (!state) return std::nullopt;
    return state->Words();
}

uint32_t TextureTypeCode(uint32_t type)
{
    using T = Shader::TextureType;
    using Tic = Tegra::Texture::TextureType;
    switch (static_cast<T>(type))
    {
    case T::Color1D: return TicCode(Tic::Texture1D);
    case T::ColorArray1D: return TicCode(Tic::Texture1DArray);
    case T::Color2D: return TicCode(Tic::Texture2D);
    case T::ColorArray2D: return TicCode(Tic::Texture2DArray);
    case T::Color3D: return TicCode(Tic::Texture3D);
    case T::ColorCube: return TicCode(Tic::TextureCubemap);
    case T::ColorArrayCube: return TicCode(Tic::TextureCubeArray);
    case T::Buffer: return TicCode(Tic::Texture1DBuffer);
    case T::Color2DRect: return TicCode(Tic::Texture2D, false);
    }
    return TicCode(Tic::Texture2D);
}

std::optional<uint32_t> ShaderTextureType(uint32_t code)
{
    using T = Shader::TextureType;
    using Tic = Tegra::Texture::TextureType;
    if (code >= 32) return std::nullopt;
    const bool normalized = (code & 16) != 0;
    switch (static_cast<Tic>(code & 15))
    {
    case Tic::Texture1D: return static_cast<uint32_t>(T::Color1D);
    case Tic::Texture2D:
    case Tic::Texture2DNoMipmap: return static_cast<uint32_t>(normalized ? T::Color2D : T::Color2DRect);
    case Tic::Texture3D: return static_cast<uint32_t>(T::Color3D);
    case Tic::TextureCubemap: return static_cast<uint32_t>(T::ColorCube);
    case Tic::Texture1DArray: return static_cast<uint32_t>(T::ColorArray1D);
    case Tic::Texture2DArray: return static_cast<uint32_t>(T::ColorArray2D);
    case Tic::Texture1DBuffer: return static_cast<uint32_t>(T::Buffer);
    case Tic::TextureCubeArray: return static_cast<uint32_t>(T::ColorArrayCube);
    }
    return std::nullopt;
}

std::optional<uint32_t> TextureFormatCode(uint32_t pixel_format)
{
    const std::optional<TextureDescriptorFormat> entry = TextureDescriptorFromPixelFormat(static_cast<VideoCore::Surface::PixelFormat>(pixel_format));
    if (!entry) return std::nullopt;
    return static_cast<uint32_t>(entry->format) | static_cast<uint32_t>(entry->red) << 7 | static_cast<uint32_t>(entry->green) << 10 |
           static_cast<uint32_t>(entry->blue) << 13 | static_cast<uint32_t>(entry->alpha) << 16 | (entry->srgb ? 1U << 19 : 0U);
}

std::optional<uint32_t> PixelFormat(uint32_t code)
{
    if (code >> 20) return std::nullopt;
    using Tegra::Texture::ComponentType;
    const auto component = [&](unsigned shift) { return static_cast<ComponentType>((code >> shift) & 7); };
    const std::optional<VideoCore::Surface::PixelFormat> format = FindPixelFormat(static_cast<Tegra::Texture::TextureFormat>(code & 127), component(7), component(10),
                                        component(13), component(16), (code >> 19) & 1);
    if (!format) return std::nullopt;
    return static_cast<uint32_t>(*format);
}

RecordedDraw LowerRecorded(const Registers & registers)
{
    ZeroedRegisters zeroed;
    RecordedDraw draw;
    for (const auto & [key, value] : registers)
    {
        if (key < RegisterCount)
            Word(*zeroed.regs, key) = value;
        else if (key == TopologyKey)
            draw.topology = static_cast<VideoCommon::IR::Topology>(value);
        else if (key == EngineHintKey)
            draw.parameter_source = static_cast<Source>(value);
    }
    const Maxwell & regs = *zeroed.regs;
    VideoCommon::IR::Lower(regs, draw.targets);
    VideoCommon::IR::Lower(regs, draw.raster);
    VideoCommon::IR::Lower(regs, draw.depth_stencil);
    VideoCommon::IR::Lower(regs, draw.blend);
    VideoCommon::IR::Lower(regs, draw.vertex_input);
    VideoCommon::IR::Lower(regs, draw.vertex_buffers);
    draw.samples = regs.tir_mode == Maxwell::TIRMode::RasterNTargetM ? static_cast<Tegra::Texture::MsaaMode>(regs.anti_alias_raster)
                                                                     : regs.anti_alias_samples_mode;
    draw.has_depth = regs.zeta_enable != 0;
    draw.captures_outputs = regs.transform_feedback_enabled != 0;
    return draw;
}
} // namespace VideoCommon::ShaderProfile::GuestState
