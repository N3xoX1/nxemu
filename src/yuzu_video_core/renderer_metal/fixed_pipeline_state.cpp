// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <bit>
#include <bitset>
#include <cstring>

#include "common/cityhash.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/ir/depth_compare.h"
#include "yuzu_video_core/renderer_metal/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_metal/ir_to_mtl.h"
#include "yuzu_video_core/renderer_metal/mtl_pipeline_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_util.h"

namespace Metal {

namespace {

/// Vertex buffer slot reserved for constant attributes. Metal has only 31
/// slots, so NumVertexArrays (32) cannot be a slot index, it trips an assertion
/// inside setBufferIndex.
constexpr uint32_t CONSTANT_ATTRIBUTE_BINDING =
    BindingMap::MAX_VERTEX_BUFFER_SLOT - BindingMap::VERTEX_BUFFER_BASE;

} // Anonymous namespace

size_t FixedPipelineState::Hash() const noexcept {
    const uint64_t hash = Common::CityHash64(reinterpret_cast<const char*>(this), sizeof(*this));
    return static_cast<size_t>(hash);
}

size_t DepthStencilState::Hash() const noexcept {
    uint64_t hash = static_cast<uint64_t>(depth_compare);
    hash = hash * 31 + static_cast<uint64_t>(depth_write);
    hash = hash * 31 + static_cast<uint64_t>(stencil_enable);

    const auto mix_face = [&hash](const StencilFace& face) {
        hash = hash * 31 + static_cast<uint64_t>(face.compare);
        hash = hash * 31 + static_cast<uint64_t>(face.fail);
        hash = hash * 31 + static_cast<uint64_t>(face.depth_fail);
        hash = hash * 31 + static_cast<uint64_t>(face.pass);
        hash = hash * 31 + face.read_mask;
        hash = hash * 31 + face.write_mask;
    };
    mix_face(front);
    mix_face(back);

    return static_cast<size_t>(hash);
}

FixedPipelineState BuildFixedPipelineState(bool supports_d24s8, const PipelineBlocks& blocks,
                                           const PipelineAttachments& attachments) {
    const IR::RasterBlock& raster = blocks.raster;
    const IR::DepthStencilBlock& depth_stencil = blocks.depth_stencil;
    const bool has_geometry_stage = blocks.has_geometry_stage;
    FixedPipelineState state{};
    // The draw manager's topology, not regs.draw's, re-classed to triangles
    // when the index pass expands it. Metal validates the pairing: a point-class
    // pipeline used with a non-point primitive is a hard error.
    state.topology_class = IrToMTL::TopologyClass(blocks.topology);
    // Without a geometry stage, Metal only depends on topology_class, not the exact
    // primitive mode (e.g. Triangles vs TriangleStrip vs Quads share one Metal pipeline).
    state.topology = has_geometry_stage ? static_cast<uint8_t>(blocks.topology) : 0u;
    // What the guest's shaders read as YDirection. Left off - setting it from
    // the guest state correlates with flicker, and the viewport code already
    // handles orientation.
    state.y_direction_negate = false;
    // NOT set from the guest state, see MakeRuntimeInfo: Apple Silicon TBDR
    // applies early-Z automatically when safe, whereas forcing [[early_fragment_tests]]
    // from DepthStencilBlock::early_tests breaks Tears of the Kingdom's deferred mural pass.
    state.force_early_z = false;
    state.ndc_minus_one_to_one = raster.negative_one_to_one != 0;
    state.xfb_enabled = blocks.captures_outputs;
    // ONLY for a draw that submits patches. These fields are live whether or
    // not a title tessellates (`patch_vertices` moves freely), so recording them
    // always mints a new key, and a recompile, for nothing.
    if (blocks.topology == IR::Topology::Patches) {
        state.tessellation_domain = static_cast<uint8_t>(raster.tess_primitive);
        state.tessellation_spacing = static_cast<uint8_t>(raster.tess_spacing);
        state.tessellation_clockwise = raster.tess_clockwise;
        state.patch_control_points = raster.patch_vertices;
    }
    // The recompiler bakes the alpha test into the fragment shader. The key keeps the guest's
    // OpenGL numbers, which the pipelines on disk have. The reference is normalized for Always
    // and Never so stale values do not mint duplicate pipelines.
    const IR::CompareOp alpha_compare = blocks.blend.alpha_compare;
    state.alpha_test_func =
        static_cast<uint32_t>(Tegra::Engines::Maxwell3D::Regs::ComparisonOp::Never_GL) +
        static_cast<uint32_t>(alpha_compare);
    const bool alpha_uses_ref =
        alpha_compare != IR::CompareOp::Always && alpha_compare != IR::CompareOp::Never;
    state.alpha_test_ref = alpha_uses_ref ? std::bit_cast<uint32_t>(blocks.blend.alpha_reference) : 0u;
    state.dual_source_blend =
        ComputeAttachment0DualSourceBlend(blocks.targets, blocks.blend) ? 1u : 0u;
    state.guest_depth_d24 = !supports_d24s8 && IR::IsD24(blocks.targets.depth_format);
    const bool depth_equal_readonly = depth_stencil.depth_test != 0 &&
                                      depth_stencil.depth_write == 0 &&
                                      depth_stencil.depth_compare == IR::CompareOp::Equal;
    state.depth_equal_readonly = depth_equal_readonly;
    if (state.guest_depth_d24 && depth_equal_readonly) {
        const MTL::Texture* depth = attachments.depth_texture;
        state.d24_frag_depth_equal = depth ? depth->textureType() == MTL::TextureType2D &&
                                                 depth->sampleCount() == 1 &&
                                                 (depth->usage() & MTL::TextureUsageShaderRead) != 0
                                           : attachments.assume_readable_depth_2d;
    }
    // Point size is only read when rasterizing points or when a geometry stage may emit points.
    state.point_size =
        (has_geometry_stage || state.topology_class == MTL::PrimitiveTopologyClassPoint)
            ? std::bit_cast<uint32_t>(raster.point_size)
            : 0u;
    state.alpha_to_coverage = raster.alpha_to_coverage != 0;
    state.alpha_to_coverage_dither = raster.alpha_to_coverage_dither != 0;
    state.alpha_to_one = raster.alpha_to_one != 0;
    // Two ways the guest asks for no rasterization: the discard, and a
    // front-and-back cull, which Metal has no cull mode for. Face culling only
    // applies to polygons/triangles, never points or lines.
    const bool cull_applies =
        has_geometry_stage || state.topology_class == MTL::PrimitiveTopologyClassTriangle;
    state.rasterizer_discard =
        raster.discard != 0 ||
        (cull_applies && raster.cull_enable != 0 && raster.cull_face == IR::CullFace::FrontAndBack);

    // Where the constant attributes will live - a slot no real stream wants.
    // CONSTANT_ATTRIBUTE_BINDING is only the preferred one.
    std::bitset<IR::VertexBuffersBlock::Count> streams_in_use;
    for (const IR::VertexInputBlock::Attribute& attrib : blocks.vertex_input.attributes) {
        if (attrib.enable != 0 && attrib.buffer < streams_in_use.size() &&
            IrToMTL::VertexFormat(attrib.layout, attrib.numeric, attrib.bgra != 0) !=
                MTL::VertexFormatInvalid) {
            streams_in_use.set(attrib.buffer);
        }
    }
    // Downwards from the preferred slot, since guests use the low ones. Capture
    // slots get skipped as well as live streams: the preferred slot lands on
    // Metal buffer 30, CAPTURE_LIMITS_BUFFER_INDEX, so a draw with constant
    // attributes during a capture put both there and one overwrote the other.
    const auto slot_taken = [&](uint32_t binding) {
        return streams_in_use.test(binding) ||
               IsCaptureReservedBufferSlot(BindingMap::VERTEX_BUFFER_BASE + binding);
    };
    uint32_t constant_binding = CONSTANT_ATTRIBUTE_BINDING;
    while (constant_binding > 0 && slot_taken(constant_binding)) {
        --constant_binding;
    }
    if (slot_taken(constant_binding)) {
        // Needs 30 simultaneous streams to reach.
        static std::atomic<uint32_t> reported{0};
        if (reported++ < 4) {
            LOG_WARNING(Render_Metal,
                        "All {} vertex slots are in use; constant attributes must share slot {}",
                        streams_in_use.count(), constant_binding);
        }
    }
    state.constant_binding = static_cast<uint8_t>(constant_binding);

    // The shader declares in_attrN at location N, so every attribute the guest
    // has enabled must appear in the descriptor or Metal rejects the pipeline.
    for (size_t index = 0; index < IR::VertexInputBlock::Count; ++index) {
        const IR::VertexInputBlock::Attribute& attrib = blocks.vertex_input.attributes[index];

        state.attribute_types[index] = static_cast<uint8_t>(AttributeTypeOf(attrib));

        // Constant attributes have no vertex stream, but the descriptor cannot
        // omit them, so they get an entry on the zero-filled null buffer.
        const bool is_constant = attrib.enable == 0;
        const MTL::VertexFormat format = is_constant
                                             ? MTL::VertexFormatFloat4
                                             : IrToMTL::VertexFormat(attrib.layout, attrib.numeric,
                                                                     attrib.bgra != 0);
        if (format == MTL::VertexFormatInvalid) {
            continue;
        }

        const uint32_t buffer_index = is_constant ? constant_binding : uint32_t{attrib.buffer};
        if (buffer_index > BindingMap::MAX_VERTEX_BUFFER_SLOT - BindingMap::VERTEX_BUFFER_BASE) {
            // Dropping loses geometry, but binding out of range aborts.
            static std::atomic<uint32_t> reported{0};
            if (reported++ < 8) {
                LOG_WARNING(Render_Metal,
                            "Vertex stream {} exceeds the Metal slot limit, dropping attribute {}",
                            buffer_index, index);
            }
            continue;
        }

        state.attributes[index].format = format;
        state.attributes[index].offset = is_constant ? 0 : attrib.offset;
        state.attributes[index].buffer_index = buffer_index;
        state.bindings[buffer_index].enabled = true;
        if (is_constant) {
            state.bindings[buffer_index].stride = 0;
            state.uses_constant_attributes = true;
        }
    }

    for (size_t index = 0; index < IR::VertexBuffersBlock::Count; ++index) {
        if (!state.bindings[index].enabled) {
            continue;
        }
        if (state.uses_constant_attributes && index == constant_binding) {
            // The constant slot keeps its zero stride and no divisor.
            continue;
        }
        state.bindings[index].stride = blocks.vertex_buffers.buffers[index].stride;
        state.bindings[index].instanced = (blocks.vertex_input.instanced_mask >> index & 1) != 0;
        state.bindings[index].divisor = blocks.vertex_input.divisors[index];
    }

    state.num_color_attachments = attachments.num_color;
    state.sample_count = attachments.sample_count;
    for (uint32_t index = 0; index < attachments.num_color; ++index) {
        state.color_attachments[index].format = attachments.formats[index];
    }

    // MSL will not compile a float4 written to an integer attachment, so the
    // output type is decided before translation. Taken from the guest formats,
    // the Metal ones above can be absent for a target nothing has drawn to yet.
    for (size_t index = 0; index < state.color_output_types.size(); ++index) {
        const VideoCore::Surface::PixelFormat pixel_format = blocks.targets.output_formats[index];
        if (pixel_format == VideoCore::Surface::PixelFormat::Invalid ||
            !VideoCore::Surface::IsPixelFormatInteger(pixel_format)) {
            continue;
        }
        state.color_output_types[index] =
            static_cast<uint8_t>(VideoCore::Surface::IsPixelFormatSignedInteger(pixel_format)
                                ? Shader::AttributeType::SignedInt
                                : Shader::AttributeType::UnsignedInt);
    }

    for (uint32_t index = 0; index < state.num_color_attachments; ++index) {
        FixedPipelineState::ColorAttachment& target = state.color_attachments[index];
        const Shader::AttributeType out_type =
            static_cast<Shader::AttributeType>(state.color_output_types[index]);
        const bool is_integer = out_type == Shader::AttributeType::SignedInt ||
                                out_type == Shader::AttributeType::UnsignedInt;
        // Metal rejects blending on integer pixel formats (matches Vulkan).
        const IR::BlendBlock::Target& blend = blocks.blend.targets[index];
        target.blend_enable = !is_integer && blend.enable != 0;
        if (target.blend_enable) {
            target.src_rgb = IrToMTL::BlendFactor(blend.src_color);
            target.dst_rgb = IrToMTL::BlendFactor(blend.dst_color);
            target.rgb_op = IrToMTL::BlendOp(blend.color_op);
            target.src_alpha = IrToMTL::BlendFactor(blend.src_alpha);
            target.dst_alpha = IrToMTL::BlendFactor(blend.dst_alpha);
            target.alpha_op = IrToMTL::BlendOp(blend.alpha_op);
        }
        target.write_mask = IrToMTL::ColorMask(blend);
    }

    return state;
}

} // namespace Metal
