// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_lowering.h"

#include <algorithm>

#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/textures/decoders.h"

namespace VideoCommon::IR {
namespace {

using Tegra::Engines::Maxwell3D; // for MAXWELL3D_REG_INDEX
using Tegra::Texture::MsaaMode;

ViewportSwizzle ToSwizzle(MaxwellRegs::ViewportSwizzle swizzle) {
    static_assert(static_cast<int>(ViewportSwizzle::NegativeW) ==
                  static_cast<int>(MaxwellRegs::ViewportSwizzle::NegativeW));
    return static_cast<ViewportSwizzle>(static_cast<std::uint32_t>(swizzle) & 7);
}

void LowerLayout(const MaxwellRegs::TileMode& mode, TargetsBlock::Surface& surface) {
    using DimensionControl = MaxwellRegs::TileMode::DimensionControl;
    if (mode.is_pitch_linear != 0) {
        surface.tiling = SurfaceTiling::Linear;
        return;
    }
    // Maxwell counts blocks in GOBs
    surface.tiling = SurfaceTiling::Block;
    surface.block_bytes_log2 =
        static_cast<std::uint8_t>(mode.block_width + Tegra::Texture::GOB_SIZE_X_SHIFT);
    surface.block_rows_log2 =
        static_cast<std::uint8_t>(mode.block_height + Tegra::Texture::GOB_SIZE_Y_SHIFT);
    surface.block_slices_log2 =
        static_cast<std::uint8_t>(mode.block_depth + Tegra::Texture::GOB_SIZE_Z_SHIFT);
    surface.kind = mode.dim_control == DimensionControl::DefineDepthSize ? SurfaceKind::Volume
                                                                        : SurfaceKind::Layered;
}

bool HasColorTarget(const MaxwellRegs::RenderTargetConfig& rt) {
    return rt.format != Tegra::RenderTargetFormat::NONE && rt.Address() != 0;
}

MsaaMode DepthSamplesMode(const MaxwellRegs& regs) {
    // Target independent rasterization: single-sample color, depth at the raster rate
    if (regs.anti_alias_raster == MaxwellRegs::AntiAliasRaster::Mode1x1 ||
        regs.anti_alias_samples_mode != MsaaMode::Msaa1x1) {
        return regs.anti_alias_samples_mode;
    }
    const MsaaMode raster_mode = static_cast<MsaaMode>(regs.anti_alias_raster);
    if (regs.tir_mode == MaxwellRegs::TIRMode::RasterNTargetM) {
        return raster_mode;
    }
    // Clears can come before the mode is set: a depth target sized for the raster samples stays
    // multisampled
    const MaxwellRegs::RenderTargetConfig& rt = regs.rt[0];
    const bool sized_for_raster = HasColorTarget(rt) &&
                                  regs.zeta_size.width == rt.width * NumSamplesX(raster_mode) &&
                                  regs.zeta_size.height == rt.height * NumSamplesY(raster_mode);
    return sized_for_raster ? raster_mode : regs.anti_alias_samples_mode;
}

} // namespace

void LowerTargets(const MaxwellRegs& regs, TargetsBlock& block) {
    const std::uint32_t count = regs.rt_control.count;
    for (std::uint32_t slot = 0; slot < count && slot < TargetsBlock::MaxColors; ++slot) {
        const MaxwellRegs::RenderTargetConfig& rt = regs.rt[slot];
        if (!HasColorTarget(rt)) {
            continue;
        }
        TargetsBlock::Surface& surface = block.colors[slot];
        surface.address = rt.Address();
        surface.format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(rt.format);
        LowerLayout(rt.tile_mode, surface);
        if (surface.tiling == SurfaceTiling::Linear) {
            // The width register holds the row pitch in bytes
            surface.pitch = rt.width;
            surface.width = rt.width / VideoCore::Surface::BytesPerBlock(surface.format);
        } else {
            surface.width = rt.width;
        }
        surface.height = rt.height;
        surface.layers = rt.depth;
        surface.layer_stride = rt.array_pitch << 2;
    }
    for (std::uint32_t i = 0; i < TargetsBlock::MaxColors; ++i) {
        block.output_slots[i] = static_cast<std::uint8_t>(regs.rt_control.Map(i));
    }
    block.color_samples = static_cast<std::uint32_t>(NumSamples(regs.anti_alias_samples_mode));
    block.depth_samples = block.color_samples;
    if (regs.zeta_enable != 0 && regs.zeta.Address() != 0) {
        TargetsBlock::Surface& depth = block.depth;
        depth.address = regs.zeta.Address();
        depth.format = VideoCore::Surface::PixelFormatFromDepthFormat(regs.zeta.format);
        depth.width = regs.zeta_size.width;
        depth.height = regs.zeta_size.height;
        LowerLayout(regs.zeta.tile_mode, depth);
        if (depth.tiling == SurfaceTiling::Linear) {
            depth.pitch = depth.width * VideoCore::Surface::BytesPerBlock(depth.format);
        }
        const bool has_depth = depth.kind == SurfaceKind::Volume ||
                               regs.zeta_size.dim_control !=
                                   MaxwellRegs::ZetaSize::DimensionControl::ArraySizeIsOne;
        depth.layers = has_depth ? regs.zeta_size.depth.Value() : 1;
        depth.layer_stride = regs.zeta.array_pitch << 2;
        block.depth_samples = static_cast<std::uint32_t>(NumSamples(DepthSamplesMode(regs)));
    }
    block.render_width = regs.surface_clip.width;
    block.render_height = regs.surface_clip.height;
}

void LowerViewports(const MaxwellRegs& regs, ViewportsBlock& block) {
    const bool lower_left = regs.window_origin.mode != MaxwellRegs::WindowOrigin::Mode::UpperLeft;
    const MaxwellRegs::SurfaceClip& clip = regs.surface_clip;
    const std::int32_t clip_height = static_cast<std::int32_t>(clip.height.Value());
    const bool whole_area = regs.viewport_scale_offset_enabled == 0;
    block.whole_render_area = whole_area ? 1 : 0;
    for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
        const MaxwellRegs::ViewportTransform& transform = regs.viewport_transform[i];
        ViewportsBlock::Viewport& viewport = block.viewports[i];
        ViewportsBlock::Scissor& scissor = block.scissors[i];
        viewport.swizzle = {ToSwizzle(transform.swizzle.x), ToSwizzle(transform.swizzle.y),
                            ToSwizzle(transform.swizzle.z), ToSwizzle(transform.swizzle.w)};
        if (whole_area) {
            // Without the transform the surface clip is the viewport and the scissor
            const float height = static_cast<float>(clip.height.Value());
            viewport.x = static_cast<float>(clip.x.Value());
            viewport.y = static_cast<float>(clip.y.Value()) + (lower_left ? height : 0.0f);
            viewport.width = static_cast<float>(clip.width.Value());
            viewport.height = lower_left ? -height : height;
            viewport.max_depth = 1.0f;
            scissor.min_x = static_cast<std::int32_t>(clip.x.Value());
            scissor.min_y = static_cast<std::int32_t>(clip.y.Value());
            scissor.max_x = scissor.min_x + static_cast<std::int32_t>(clip.width.Value());
            scissor.max_y = scissor.min_y + clip_height;
            block.scissor_mask |= 1U << i;
            continue;
        }
        viewport.x = transform.translate_x - transform.scale_x;
        viewport.width = transform.scale_x * 2.0f;
        viewport.y = transform.translate_y - transform.scale_y;
        viewport.height = transform.scale_y * 2.0f;
        if (lower_left) {
            // Rows count up from the bottom of the surface clip
            viewport.y = static_cast<float>(clip_height) - viewport.y;
            viewport.height = -viewport.height;
        }
        const float near_scale = regs.depth_mode == MaxwellRegs::DepthMode::MinusOneToOne ? 1.0f
                                                                                         : 0.0f;
        viewport.min_depth = transform.translate_z - transform.scale_z * near_scale;
        viewport.max_depth = transform.translate_z + transform.scale_z;

        const MaxwellRegs::ScissorTest& src = regs.scissor_test[i];
        if (src.enable == 0) {
            continue;
        }
        std::int32_t min_y = static_cast<std::int32_t>(src.min_y.Value());
        std::int32_t max_y = static_cast<std::int32_t>(src.max_y.Value());
        if (lower_left) {
            const std::int32_t flipped_min = clip_height - max_y;
            max_y = clip_height - min_y;
            min_y = flipped_min;
        }
        scissor.min_x = static_cast<std::int32_t>(src.min_x.Value());
        scissor.max_x = static_cast<std::int32_t>(src.max_x.Value());
        scissor.min_y = std::max(min_y, 0);
        scissor.max_y = std::max(max_y, 0);
        block.scissor_mask |= 1U << i;
    }
}

void LowerVertexBuffers(const MaxwellRegs& regs, VertexBuffersBlock& block) {
    for (std::size_t i = 0; i < VertexBuffersBlock::Count; ++i) {
        const MaxwellRegs::VertexStream& stream = regs.vertex_streams[i];
        VertexBuffersBlock::Buffer& buffer = block.buffers[i];
        buffer.stride = stream.stride;
        if (!stream.IsEnabled()) {
            continue;
        }
        buffer.address = stream.Address();
        // The limit register is the last valid byte
        buffer.size = regs.vertex_stream_limits[i].Address() + 1 - buffer.address;
    }
}

void LowerPrograms(const MaxwellRegs& regs, ProgramTable& table, ProgramNames& names,
                   ProgramsBlock& block) {
    const GpuAddress code_base = regs.program_region.Address();
    for (std::size_t i = 0; i < ProgramsBlock::Count; ++i) {
        if (!regs.IsShaderConfigEnabled(i)) {
            continue;
        }
        if (i == static_cast<std::size_t>(MaxwellRegs::ShaderType::Pixel) &&
            regs.rasterize_enable == 0) {
            continue;
        }
        const ProgramSource source{code_base, code_base + regs.pipelines[i].offset};
        if (names.handles[i] == 0 || names.sources[i] != source) {
            names.sources[i] = source;
            names.handles[i] = table.Handle(source);
        }
        block.programs[i] = names.handles[i];
    }
}

std::array<std::uint8_t, MaxwellRegs::NUM_REGS> LoweredRegisterKinds() {
    std::array<std::uint8_t, MaxwellRegs::NUM_REGS> table{};
    const auto mark = [&table](std::size_t first, std::size_t bytes, BlockKind kind) {
        for (std::size_t i = first; i < first + (bytes + 3) / 4; ++i) {
            table[i] |= KindBit(kind);
        }
    };
#define IR_FIELD(field)                                                                            \
    MAXWELL3D_REG_INDEX(field), sizeof(static_cast<const MaxwellRegs*>(nullptr)->field)
    mark(IR_FIELD(rt), BlockKind::Targets);
    mark(IR_FIELD(rt_control), BlockKind::Targets);
    mark(IR_FIELD(zeta), BlockKind::Targets);
    mark(IR_FIELD(zeta_size), BlockKind::Targets);
    mark(IR_FIELD(zeta_enable), BlockKind::Targets);
    mark(IR_FIELD(anti_alias_samples_mode), BlockKind::Targets);
    mark(IR_FIELD(anti_alias_raster), BlockKind::Targets);
    mark(IR_FIELD(tir_mode), BlockKind::Targets);
    mark(IR_FIELD(surface_clip), BlockKind::Targets);

    mark(IR_FIELD(viewport_transform), BlockKind::Viewports);
    mark(IR_FIELD(scissor_test), BlockKind::Viewports);
    mark(IR_FIELD(window_origin), BlockKind::Viewports);
    mark(IR_FIELD(depth_mode), BlockKind::Viewports);
    mark(IR_FIELD(viewport_scale_offset_enabled), BlockKind::Viewports);
    mark(IR_FIELD(surface_clip), BlockKind::Viewports);

    mark(IR_FIELD(vertex_streams), BlockKind::VertexBuffers);
    mark(IR_FIELD(vertex_stream_limits), BlockKind::VertexBuffers);

    mark(IR_FIELD(program_region), BlockKind::Programs);
    mark(IR_FIELD(pipelines), BlockKind::Programs);
    mark(IR_FIELD(rasterize_enable), BlockKind::Programs);
#undef IR_FIELD
    return table;
}

} // namespace VideoCommon::IR
