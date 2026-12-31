// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include "common/bit_cast.h"
#include "common/cityhash.h"
#include <array>
#include <cstdint>
#include "common/polyfill_ranges.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/guest_pipeline_state.h"

namespace VideoCommon {
namespace {
using VideoCore::Surface::PixelFormat;

/// The key stores color formats with the numbers of the Maxwell registers
struct ColorFormatNumbers {
    static constexpr size_t NumFormats = static_cast<size_t>(PixelFormat::MaxColorFormat);
    std::array<uint8_t, NumFormats> plain{};
    std::array<uint8_t, NumFormats> opaque{}; ///< when the fourth component is padding

    ColorFormatNumbers() {
        using Format = Tegra::RenderTargetFormat;
        // Formats with an alpha component come before the ones that only pad it
        static constexpr std::array FORMATS{
            Format::R32G32B32A32_FLOAT, Format::R32G32B32A32_SINT,  Format::R32G32B32A32_UINT,
            Format::R32G32B32X32_FLOAT, Format::R32G32B32X32_SINT,  Format::R32G32B32X32_UINT,
            Format::R16G16B16A16_UNORM, Format::R16G16B16A16_SNORM, Format::R16G16B16A16_SINT,
            Format::R16G16B16A16_UINT,  Format::R16G16B16A16_FLOAT, Format::R32G32_FLOAT,
            Format::R32G32_SINT,        Format::R32G32_UINT,        Format::R16G16B16X16_FLOAT,
            Format::A8R8G8B8_UNORM,     Format::A8R8G8B8_SRGB,      Format::A2B10G10R10_UNORM,
            Format::A2B10G10R10_UINT,   Format::A8B8G8R8_UNORM,     Format::A8B8G8R8_SRGB,
            Format::A8B8G8R8_SNORM,     Format::A8B8G8R8_SINT,      Format::A8B8G8R8_UINT,
            Format::R16G16_UNORM,       Format::R16G16_SNORM,       Format::R16G16_SINT,
            Format::R16G16_UINT,        Format::R16G16_FLOAT,       Format::A2R10G10B10_UNORM,
            Format::B10G11R11_FLOAT,    Format::R32_SINT,           Format::R32_UINT,
            Format::R32_FLOAT,          Format::X8R8G8B8_UNORM,     Format::X8R8G8B8_SRGB,
            Format::R5G6B5_UNORM,       Format::A1R5G5B5_UNORM,     Format::R8G8_UNORM,
            Format::R8G8_SNORM,         Format::R8G8_SINT,          Format::R8G8_UINT,
            Format::R16_UNORM,          Format::R16_SNORM,          Format::R16_SINT,
            Format::R16_UINT,           Format::R16_FLOAT,          Format::R8_UNORM,
            Format::R8_SNORM,           Format::R8_SINT,            Format::R8_UINT,
            Format::X1R5G5B5_UNORM,     Format::X8B8G8R8_UNORM,     Format::X8B8G8R8_SRGB,
        };
        for (const Format format : FORMATS) {
            const size_t index = static_cast<size_t>(
                VideoCore::Surface::PixelFormatFromRenderTargetFormat(format));
            const uint8_t number = static_cast<uint8_t>(format);
            if (plain[index] == 0) {
                plain[index] = number;
            }
            opaque[index] = number;
        }
    }
};

const ColorFormatNumbers COLOR_FORMAT_NUMBERS;

uint8_t ColorFormatNumber(PixelFormat format, bool is_opaque) {
    if (format == PixelFormat::Invalid) {
        return static_cast<uint8_t>(Tegra::RenderTargetFormat::NONE);
    }
    const size_t index = static_cast<size_t>(format);
    return is_opaque ? COLOR_FORMAT_NUMBERS.opaque[index] : COLOR_FORMAT_NUMBERS.plain[index];
}

uint32_t DepthFormatNumber(PixelFormat format) {
    switch (format) {
    case PixelFormat::D24_UNORM_S8_UINT:
        return static_cast<uint32_t>(Tegra::DepthFormat::S8Z24_UNORM);
    case PixelFormat::D32_FLOAT:
        return static_cast<uint32_t>(Tegra::DepthFormat::Z32_FLOAT);
    case PixelFormat::D16_UNORM:
        return static_cast<uint32_t>(Tegra::DepthFormat::Z16_UNORM);
    case PixelFormat::S8_UINT:
        return static_cast<uint32_t>(Tegra::DepthFormat::S8_UINT);
    case PixelFormat::D32_FLOAT_S8_UINT:
        return static_cast<uint32_t>(Tegra::DepthFormat::Z32_FLOAT_X24S8_UINT);
    case PixelFormat::X8_D24_UNORM:
        return static_cast<uint32_t>(Tegra::DepthFormat::X8Z24_UNORM);
    case PixelFormat::S8_UINT_D24_UNORM:
        return static_cast<uint32_t>(Tegra::DepthFormat::Z24_UNORM_S8_UINT);
    default:
        return 0;
    }
}

template <typename Face>
void PackStencilFace(const IR::DepthStencilBlock::Face& src, Face& face) {
    face.action_stencil_fail.Assign(static_cast<uint32_t>(src.fail));
    face.action_depth_fail.Assign(static_cast<uint32_t>(src.depth_fail));
    face.action_depth_pass.Assign(static_cast<uint32_t>(src.pass));
    face.test_func.Assign(static_cast<uint32_t>(src.compare));
}

} // Anonymous namespace

void FixedPipelineState::RefreshFromBlocks(const IR::DrawBlocks& blocks,
                                           const DynamicFeatures& features, RefreshFlags& dirty) {
    const IR::TargetsBlock& targets = *blocks.targets;
    const IR::RasterBlock& raster = *blocks.raster;
    const IR::DepthStencilBlock& depth_stencil = *blocks.depth_stencil;
    const IR::BlendBlock& blend = *blocks.blend;
    const IR::VertexBuffersBlock& vertex_buffers = *blocks.vertex_buffers;
    const IR::Topology draw_topology = blocks.command.args.topology;

    raw1 = 0;
    extended_dynamic_state.Assign(features.has_extended_dynamic_state ? 1 : 0);
    extended_dynamic_state_2.Assign(features.has_extended_dynamic_state_2 ? 1 : 0);
    extended_dynamic_state_2_extra.Assign(features.has_extended_dynamic_state_2_extra ? 1 : 0);
    extended_dynamic_state_3_blend.Assign(features.has_extended_dynamic_state_3_blend ? 1 : 0);
    extended_dynamic_state_3_enables.Assign(features.has_extended_dynamic_state_3_enables ? 1 : 0);
    dynamic_vertex_input.Assign(features.has_dynamic_vertex_input ? 1 : 0);
    xfb_enabled.Assign(blocks.transform_feedback->enable);
    if (xfb_enabled) {
        VideoCommon::RefreshTransformFeedbackState(xfb_state, *blocks.transform_feedback);
    }
    ndc_minus_one_to_one.Assign(raster.negative_one_to_one);
    polygon_mode.Assign(static_cast<uint32_t>(raster.polygon_mode));
    tessellation_primitive.Assign(static_cast<uint32_t>(raster.tess_primitive));
    tessellation_spacing.Assign(static_cast<uint32_t>(raster.tess_spacing));
    tessellation_clockwise.Assign(raster.tess_clockwise);
    patch_control_points_minus_one.Assign(static_cast<uint32_t>(raster.patch_vertices) - 1);
    topology.Assign(static_cast<uint32_t>(draw_topology));
    msaa_mode.Assign(static_cast<Tegra::Texture::MsaaMode>(raster.samples));

    const bool cached_dual_source_blend = dual_source_blend != 0;
    raw2 = 0;
    tir_resolve_color.Assign(raster.resolve_color);
    dual_source_blend.Assign(cached_dual_source_blend);
    vertex_stride_workaround.Assign(
        features.has_vertex_stride_workaround && !features.has_dynamic_vertex_input ? 1 : 0);
    alpha_test_func.Assign(static_cast<uint32_t>(blend.alpha_compare));
    early_z.Assign(depth_stencil.early_tests);
    depth_enabled.Assign(targets.depth_format != PixelFormat::Invalid ? 1 : 0);
    depth_format.Assign(DepthFormatNumber(targets.depth_format));
    y_negate.Assign(raster.lower_left_origin);
    provoking_vertex_last.Assign(raster.provoking_vertex_last);
    conservative_raster_enable.Assign(raster.conservative);
    smooth_lines.Assign(raster.smooth_lines);
    alpha_to_coverage_enabled.Assign(raster.alpha_to_coverage);
    alpha_to_one_enabled.Assign(raster.alpha_to_one);
    alpha_to_coverage_dither.Assign(raster.alpha_to_coverage_dither);
    app_stage.Assign(blocks.command.args.host_draw_parameters != 0
                         ? VideoCommon::IR::DrawParameterSource::Host
                         : VideoCommon::IR::DrawParameterSource::Guest);

    bool color_formats_changed = false;
    for (size_t i = 0; i < color_formats.size(); ++i) {
        // Match the framebuffer even if an inactive or empty MRT slot retains its format.
        const uint8_t format = ColorFormatNumber(targets.colors[i].HasAttachment()
                                                ? targets.output_formats[i]
                                                : PixelFormat::Invalid,
                                            ((targets.opaque_outputs >> i) & 1) != 0);
        color_formats_changed |= color_formats[i] != format;
        color_formats[i] = format;
    }
    if (extended_dynamic_state_3_blend && color_formats_changed) {
        // The dynamic blend enable depends on the render target formats.
        dirty.blending = true;
        dirty.blend_enable = true;
    }
    alpha_test_ref = Common::BitCast<uint32_t>(blend.alpha_reference);
    point_size = Common::BitCast<uint32_t>(raster.point_size);
    NormalizeInactiveFields();

    if (dirty.vertex_input) {
        const IR::VertexInputBlock& input = *blocks.vertex_input;
        if (features.has_dynamic_vertex_input) {
            // Dirty flag will be reset by the command buffer update
            attribute_types = 0;
            for (size_t i = 0; i < input.attributes.size(); ++i) {
                // Attributes that read no buffer are all zero: type None
                attribute_types |=
                    static_cast<uint64_t>(IR::KindOfNumber(input.attributes[i].numeric))
                    << (i * 2);
            }
        } else {
            dirty.vertex_input = false;
            uint32_t read_streams = 0;
            for (size_t index = 0; index < attributes.size(); ++index) {
                const IR::VertexInputBlock::Attribute& src = input.attributes[index];
                VertexAttribute& attribute = attributes[index];
                attribute.raw = 0;
                if (src.enable == 0) {
                    continue;
                }
                attribute.enabled.Assign(1);
                attribute.buffer.Assign(src.buffer);
                attribute.offset.Assign(src.offset);
                attribute.type.Assign(static_cast<uint32_t>(src.numeric));
                attribute.size.Assign(static_cast<uint32_t>(src.layout));
                attribute.bgra.Assign(src.bgra);
                read_streams |= 1U << src.buffer;
            }
            // The step rate of a stream no attribute reads does not change the draw
            const uint32_t instanced = input.instanced_mask & read_streams;
            enabled_divisors = instanced;
            for (size_t index = 0; index < binding_divisors.size(); ++index) {
                binding_divisors[index] = ((instanced >> index) & 1) != 0 ? input.divisors[index] : 0;
            }
        }
    }
    if (dirty.viewport_swizzles) {
        dirty.viewport_swizzles = false;
        for (size_t i = 0; i < viewport_swizzles.size(); ++i) {
            uint32_t swizzles = 0;
            for (size_t component = 0; component < 4; ++component) {
                swizzles |= static_cast<uint32_t>(blocks.viewports->viewports[i].swizzle[component])
                            << (component * 4);
            }
            viewport_swizzles[i] = static_cast<uint16_t>(swizzles);
        }
    }
    dynamic_state.raw1 = 0;
    dynamic_state.raw2 = 0;
    if (!extended_dynamic_state) {
        PackStencilFace(depth_stencil.front, dynamic_state.front);
        PackStencilFace(depth_stencil.back, dynamic_state.back);
        dynamic_state.stencil_enable.Assign(depth_stencil.stencil_test);
        dynamic_state.depth_write_enable.Assign(depth_stencil.depth_write);
        dynamic_state.depth_bounds_enable.Assign(depth_stencil.bounds_test);
        dynamic_state.depth_test_enable.Assign(depth_stencil.depth_test);
        dynamic_state.front_face.Assign(static_cast<uint32_t>(raster.front_face));
        dynamic_state.depth_test_func.Assign(static_cast<uint32_t>(depth_stencil.depth_compare));
        dynamic_state.cull_face.Assign(static_cast<uint32_t>(raster.cull_face));
        dynamic_state.cull_enable.Assign(raster.cull_enable);
        for (size_t i = 0; i < vertex_strides.size(); ++i) {
            vertex_strides[i] = static_cast<uint16_t>(vertex_buffers.buffers[i].stride);
        }
    } else if (vertex_stride_workaround) {
        // Strides stay dynamic, but they select the vertex attribute formats. Streams without a
        // buffer are zeroed so their stale strides do not create redundant pipelines.
        for (size_t i = 0; i < vertex_strides.size(); ++i) {
            const IR::VertexBuffersBlock::Buffer& buffer = vertex_buffers.buffers[i];
            vertex_strides[i] = static_cast<uint16_t>(buffer.address != 0 ? buffer.stride : 0);
        }
    }
    if (!extended_dynamic_state_2_extra) {
        dynamic_state.logic_op.Assign(static_cast<uint32_t>(blend.logic_op));
        if (!extended_dynamic_state_2) {
            dynamic_state.rasterize_enable.Assign(raster.discard == 0 ? 1 : 0);
            dynamic_state.primitive_restart_enable.Assign(raster.primitive_restart);
            dynamic_state.depth_bias_enable.Assign(IR::DepthBiasApplies(raster, draw_topology) ? 1
                                                                                               : 0);
        }
    }
    if (!extended_dynamic_state_3_blend && dirty.blending) {
        dirty.blending = false;
        for (size_t index = 0; index < attachments.size(); ++index) {
            const IR::BlendBlock::Target& target = blend.targets[index];
            BlendingAttachment& attachment = attachments[index];
            attachment.raw = target.write_mask;
            if (target.enable == 0) {
                continue;
            }
            attachment.equation_rgb.Assign(static_cast<uint32_t>(target.color_op));
            attachment.equation_a.Assign(static_cast<uint32_t>(target.alpha_op));
            attachment.factor_source_rgb.Assign(static_cast<uint32_t>(target.src_color));
            attachment.factor_dest_rgb.Assign(static_cast<uint32_t>(target.dst_color));
            attachment.factor_source_a.Assign(static_cast<uint32_t>(target.src_alpha));
            attachment.factor_dest_a.Assign(static_cast<uint32_t>(target.dst_alpha));
            attachment.enable.Assign(1);
        }
    }
    if (!extended_dynamic_state_3_enables) {
        dynamic_state.logic_op_enable.Assign(blend.logic_op_enable);
        dynamic_state.depth_clamp_disabled.Assign(raster.depth_clamp == 0 ? 1 : 0);
    }
    // The shader output interface is static even when the blend equation is dynamic.
    // Only this mode belongs in the key; ordinary blend factors remain dynamic.
    if (!extended_dynamic_state_3_blend || color_formats_changed || dirty.blending ||
        dirty.blend_enable) {
        const PixelFormat format = targets.output_formats[0];
        dual_source_blend.Assign(blend.targets[0].enable != 0 && format != PixelFormat::Invalid &&
                                         !VideoCore::Surface::IsPixelFormatInteger(format) &&
                                         UsesSecondSource(blend.targets[0])
                                     ? 1
                                     : 0);
    }
}

void FixedPipelineState::MaskUnusedState(uint64_t type_mask) noexcept {
    if (extended_dynamic_state_3_blend == 0) {
        for (size_t index = 0; index < attachments.size(); ++index) {
            if (color_formats[index] == static_cast<uint8_t>(Tegra::RenderTargetFormat::NONE)) {
                attachments[index].raw = 0;
            }
        }
    }
    if (dynamic_vertex_input != 0) {
        attribute_types &= type_mask;
        return;
    }
    uint32_t read_streams = 0;
    for (size_t index = 0; index < attributes.size(); ++index) {
        VertexAttribute& attribute = attributes[index];
        if (((type_mask >> (index * 2)) & 3) == 0) {
            attribute.raw = 0;
        }
        if (attribute.enabled != 0) {
            read_streams |= 1U << attribute.buffer;
        }
    }
    for (size_t index = 0; index < vertex_strides.size(); ++index) {
        if (((read_streams >> index) & 1) == 0) {
            vertex_strides[index] = 0;
            binding_divisors[index] = 0;
            enabled_divisors &= ~(uint64_t{1} << index);
        }
    }
}

void FixedPipelineState::RestoreMaskedFields(const MaskedFields& fields) noexcept {
    attribute_types = fields.attribute_types;
    if (extended_dynamic_state_3_blend == 0) {
        attachments = fields.attachments;
    }
    if (dynamic_vertex_input == 0) {
        attributes = fields.attributes;
        binding_divisors = fields.binding_divisors;
    }
}

void FixedPipelineState::SaveMaskedFields(MaskedFields& fields) const noexcept {
    fields.attribute_types = attribute_types;
    if (extended_dynamic_state_3_blend == 0) {
        fields.attachments = attachments;
    }
    if (dynamic_vertex_input == 0) {
        fields.attributes = attributes;
        fields.binding_divisors = binding_divisors;
    }
}

GuestPipelineState GuestPipelineState::Capture(const IR::DrawBlocks& blocks) {
    GuestPipelineState result;
    result.Refresh(blocks, ~IR::GroupMask{});
    return result;
}

void GuestPipelineState::Refresh(const IR::DrawBlocks& blocks, IR::GroupMask changes) {
    using IR::StateGroup;
    const bool blending =
        (changes & IR::GroupRange(StateGroup::ColorMasks, StateGroup::BlendEquations)) != 0;
    FixedPipelineState::RefreshFlags dirty{
        (changes & IR::GroupRange(StateGroup::VertexInput, StateGroup::VertexNumbers)) != 0,
        (changes & IR::GroupBit(StateGroup::ViewportSwizzles)) != 0, blending, blending};
    complete.RefreshFromBlocks(blocks, DynamicFeatures{}, dirty);
    if (complete.xfb_enabled == 0) {
        complete.xfb_state = {};
    }
    if ((changes & IR::GroupBit(StateGroup::VertexStrides)) != 0) {
        enabled_vertex_streams = 0;
        for (size_t index = 0; index < blocks.vertex_buffers->buffers.size(); ++index) {
            if (blocks.vertex_buffers->buffers[index].address != 0) {
                enabled_vertex_streams |= 1U << index;
            }
        }
    }
}

FixedPipelineState GuestPipelineState::Project(const DynamicFeatures& features) const {
    FixedPipelineState result = complete;
    result.NormalizeInactiveFields();
    result.extended_dynamic_state.Assign(features.has_extended_dynamic_state);
    result.extended_dynamic_state_2.Assign(features.has_extended_dynamic_state_2);
    result.extended_dynamic_state_2_extra.Assign(features.has_extended_dynamic_state_2_extra);
    result.extended_dynamic_state_3_blend.Assign(features.has_extended_dynamic_state_3_blend);
    result.extended_dynamic_state_3_enables.Assign(features.has_extended_dynamic_state_3_enables);
    result.dynamic_vertex_input.Assign(features.has_dynamic_vertex_input);
    const bool stride_workaround = features.has_vertex_stride_workaround &&
                                   !features.has_dynamic_vertex_input;
    result.vertex_stride_workaround.Assign(stride_workaround);
    // These masks select the fields written by the existing DynamicState Refresh methods.
    uint32_t mask1 = features.has_extended_dynamic_state ? 0U : 0x7U;
    uint32_t mask2 = features.has_extended_dynamic_state ? 0U : UINT32_MAX;
    if (!features.has_extended_dynamic_state_2_extra) {
        mask1 |= features.has_extended_dynamic_state_2 ? 0x3c0U : 0x3f8U;
    }
    if (!features.has_extended_dynamic_state_3_enables) {
        mask1 |= 0xc00U;
    }
    result.dynamic_state.raw1 &= mask1;
    result.dynamic_state.raw2 &= mask2;
    if (features.has_extended_dynamic_state_3_blend) {
        result.attachments = {};
    }
    if (features.has_dynamic_vertex_input) {
        static constexpr std::array types{0U, 1U, 1U, 2U, 3U, 1U, 1U, 1U};
        result.attribute_types = 0;
        for (size_t i = 0; i < complete.attributes.size(); ++i) {
            const FixedPipelineState::VertexAttribute& attr = complete.attributes[i];
            if (attr.enabled) {
                result.attribute_types |= uint64_t{types[attr.type]} << (i * 2);
            }
        }
        result.attributes = {};
        result.binding_divisors = {};
    }
    if (features.has_extended_dynamic_state) {
        for (size_t i = 0; i < result.vertex_strides.size(); ++i) {
            if (!stride_workaround || (enabled_vertex_streams & (1U << i)) == 0) {
                result.vertex_strides[i] = 0;
            }
        }
    }
    return result;
}

std::vector<uint32_t> GuestPipelineState::Words() const {
    std::vector<uint32_t> words(WordCount);
    WriteWords(std::span<uint32_t, WordCount>(words.data(), words.size()));
    return words;
}

void GuestPipelineState::WriteWords(std::span<uint32_t, WordCount> words) const {
    size_t cursor{};
    const auto push = [&](uint32_t value) { words[cursor++] = value; };
    const FixedPipelineState& s = complete;
    push(1U); push(s.raw1); push(s.raw2); push(enabled_vertex_streams);
    for (uint8_t x : s.color_formats) push(x);
    push(s.alpha_test_ref);
    push(s.point_size);
    for (uint16_t x : s.viewport_swizzles) push(x);
    push(static_cast<uint32_t>(s.enabled_divisors));
    push(static_cast<uint32_t>(s.enabled_divisors >> 32));
    push(s.dynamic_state.raw1);
    push(s.dynamic_state.raw2);
    for (FixedPipelineState::BlendingAttachment x : s.attachments) push(x.raw);
    for (FixedPipelineState::VertexAttribute x : s.attributes) push(x.raw);
    for (uint32_t x : s.binding_divisors) push(x);
    for (uint16_t x : s.vertex_strides) push(x);
    for (VideoCommon::TransformFeedbackState::Layout x : s.xfb_state.layouts) {
        push(x.stream); push(x.varying_count); push(x.stride);
    }
    for (const VideoCommon::TransformFeedbackState::Varyings& stream : s.xfb_state.varyings) {
        for (size_t i = 0; i < stream.size(); i += 4) {
            push(stream[i] | (stream[i + 1] << 8) | (stream[i + 2] << 16) |
                 (static_cast<uint32_t>(stream[i + 3]) << 24));
        }
    }
    ASSERT(cursor == WordCount);
}

std::optional<GuestPipelineState> GuestPipelineState::FromWords(std::span<const uint32_t> words) {
    GuestPipelineState result;
    if (words.size() != WordCount || words[0] != 1) return std::nullopt;
    size_t cursor = 1;
    const auto next = [&]() { return words[cursor++]; };
    FixedPipelineState& s = result.complete;
    s.raw1 = next();
    s.raw2 = next();
    result.enabled_vertex_streams = next();
    if ((s.raw1 & 63U) != 0 || s.vertex_stride_workaround != 0) return std::nullopt;
    for (uint8_t& x : s.color_formats) x = static_cast<uint8_t>(next());
    s.alpha_test_ref = next();
    s.point_size = next();
    for (uint16_t& x : s.viewport_swizzles) x = static_cast<uint16_t>(next());
    const uint64_t low = next();
    s.enabled_divisors = low | (uint64_t{next()} << 32);
    s.dynamic_state.raw1 = next();
    s.dynamic_state.raw2 = next();
    for (FixedPipelineState::BlendingAttachment& x : s.attachments) x.raw = next();
    for (FixedPipelineState::VertexAttribute& x : s.attributes) x.raw = next();
    for (uint32_t& x : s.binding_divisors) x = next();
    for (uint16_t& x : s.vertex_strides) x = static_cast<uint16_t>(next());
    for (VideoCommon::TransformFeedbackState::Layout& x : s.xfb_state.layouts) {
        x.stream = next(); x.varying_count = next(); x.stride = next();
    }
    for (VideoCommon::TransformFeedbackState::Varyings& stream : s.xfb_state.varyings) {
        for (size_t i = 0; i < stream.size(); i += 4) {
            const uint32_t packed = next();
            for (size_t byte = 0; byte < 4; ++byte) {
                stream[i + byte] = static_cast<uint8_t>(packed >> (byte * 8));
            }
        }
    }
    // Reject values truncated by narrower fields rather than silently changing a recipe.
    std::array<uint32_t, WordCount> canonical;
    result.WriteWords(canonical);
    if (!std::equal(words.begin(), words.end(), canonical.begin())) return std::nullopt;
    // Accept older recipes with ignored alpha-test references, but project and
    // re-export only their canonical representation going forward.
    result.complete.NormalizeInactiveFields();
    return result;
}

size_t FixedPipelineState::Hash() const noexcept {
    const uint64_t hash = Common::CityHash64(reinterpret_cast<const char*>(this), Size());
    return static_cast<size_t>(hash);
}

bool FixedPipelineState::operator==(const FixedPipelineState& rhs) const noexcept {
    return std::memcmp(this, &rhs, Size()) == 0;
}

} // namespace VideoCommon
