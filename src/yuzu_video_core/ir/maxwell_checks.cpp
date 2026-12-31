// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_checks.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "video_settings.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/textures/texture.h"

namespace VideoCommon::IR {
namespace {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;
using VideoCore::Surface::BytesPerBlock;

ImageInfo ColorTarget(const Maxwell::RenderTargetConfig& ct, Tegra::Texture::MsaaMode msaa_mode) {
    ImageInfo info;
    info.forced_flushed = ct.tile_mode.is_pitch_linear && !videoSettings.use_reactive_flushing;
    info.dma_downloaded = info.forced_flushed;
    info.format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(ct.format);
    info.rescaleable = false;
    if (ct.tile_mode.is_pitch_linear) {
        ASSERT(ct.tile_mode.dim_control == Maxwell::TileMode::DimensionControl::DefineArraySize);
        info.type = ImageType::Linear;
        info.pitch = ct.width;
        info.size = Extent3D{
            .width = info.pitch / BytesPerBlock(info.format),
            .height = ct.height,
            .depth = 1,
        };
        return info;
    }
    info.size.width = ct.width;
    info.size.height = ct.height;
    info.layer_stride = ct.array_pitch * 4;
    info.maybe_unaligned_layer_stride = info.layer_stride;
    info.num_samples = NumSamples(msaa_mode);
    info.block = Extent3D{
        .width = ct.tile_mode.block_width,
        .height = ct.tile_mode.block_height,
        .depth = ct.tile_mode.block_depth,
    };
    if (ct.tile_mode.dim_control == Maxwell::TileMode::DimensionControl::DefineDepthSize) {
        info.type = ImageType::e3D;
        info.size.depth = ct.depth;
    } else {
        info.rescaleable = info.block.depth == 0;
        info.rescaleable &= info.size.height > RescaleHeightThreshold;
        info.downscaleable = info.size.height > DownscaleHeightThreshold;
        info.type = ImageType::e2D;
        info.resources.layers = ct.depth;
    }
    return info;
}

ImageInfo DepthTarget(const Maxwell::Zeta& zt, const Maxwell::ZetaSize& zt_size,
                      Tegra::Texture::MsaaMode msaa_mode) {
    ImageInfo info;
    info.forced_flushed = zt.tile_mode.is_pitch_linear && !videoSettings.use_reactive_flushing;
    info.dma_downloaded = info.forced_flushed;
    info.format = VideoCore::Surface::PixelFormatFromDepthFormat(zt.format);
    info.size.width = zt_size.width;
    info.size.height = zt_size.height;
    info.rescaleable = false;
    info.resources.levels = 1;
    info.layer_stride = zt.array_pitch * 4;
    info.maybe_unaligned_layer_stride = info.layer_stride;
    info.num_samples = NumSamples(msaa_mode);
    info.block = Extent3D{
        .width = zt.tile_mode.block_width,
        .height = zt.tile_mode.block_height,
        .depth = zt.tile_mode.block_depth,
    };
    if (zt.tile_mode.is_pitch_linear) {
        ASSERT(zt.tile_mode.dim_control == Maxwell::TileMode::DimensionControl::DefineArraySize);
        info.type = ImageType::Linear;
        info.pitch = info.size.width * BytesPerBlock(info.format);
    } else if (zt.tile_mode.dim_control == Maxwell::TileMode::DimensionControl::DefineDepthSize) {
        ASSERT(zt_size.dim_control == Maxwell::ZetaSize::DimensionControl::ArraySizeIsOne);
        info.type = ImageType::e3D;
        info.size.depth = zt_size.depth;
    } else {
        // Small color targets stay native; their depth-only prepass must use the
        // same pixel grid rather than being scaled and blitted back down.
        info.rescaleable = info.block.depth == 0 && info.size.height > RescaleHeightThreshold;
        info.downscaleable = info.size.height > DownscaleHeightThreshold;
        info.type = ImageType::e2D;
        switch (zt_size.dim_control) {
        case Maxwell::ZetaSize::DimensionControl::DefineArraySize:
            info.resources.layers = zt_size.depth;
            break;
        case Maxwell::ZetaSize::DimensionControl::ArraySizeIsOne:
            info.resources.layers = 1;
            break;
        }
    }
    return info;
}

bool DepthTargetOf(const Maxwell& regs, ImageInfo& out_info, GPUVAddr& out_addr) {
    if (!regs.zeta_enable) {
        return false;
    }
    const GPUVAddr gpu_addr = regs.zeta.Address();
    if (gpu_addr == 0) {
        return false;
    }
    Tegra::Texture::MsaaMode depth_samples = regs.anti_alias_samples_mode;
    // TIR is only emulated with single-sample color targets.
    if (regs.anti_alias_raster != Maxwell::AntiAliasRaster::Mode1x1 &&
        regs.anti_alias_samples_mode == Tegra::Texture::MsaaMode::Msaa1x1) {
        const Tegra::Texture::MsaaMode raster_mode =
            static_cast<Tegra::Texture::MsaaMode>(regs.anti_alias_raster);
        bool use_raster = regs.tir_mode == Maxwell::TIRMode::RasterNTargetM;
        if (!use_raster) {
            // Clears can come before tir_mode is enabled. Keep a depth buffer sized for the
            // raster samples multisampled, or it switches between 1x and MSAA every frame.
            const Maxwell::RenderTargetConfig& rt0 = regs.rt[0];
            use_raster = rt0.Address() != 0 && rt0.format != Tegra::RenderTargetFormat::NONE &&
                         regs.zeta_size.width == rt0.width * NumSamplesX(raster_mode) &&
                         regs.zeta_size.height == rt0.height * NumSamplesY(raster_mode);
        }
        if (use_raster) {
            depth_samples = raster_mode;
        }
    }
    out_info = DepthTarget(regs.zeta, regs.zeta_size, depth_samples);
    out_addr = gpu_addr;
    return true;
}

/// Same image description
bool SameRenderTargetInfo(const ImageInfo& lhs, const ImageInfo& rhs) {
    // A linear image has no block: the register path can leave a size there
    const bool same_block =
        lhs.type == ImageType::Linear ||
        (lhs.block.width == rhs.block.width && lhs.block.height == rhs.block.height &&
         lhs.block.depth == rhs.block.depth);
    return lhs.format == rhs.format && lhs.type == rhs.type && lhs.resources == rhs.resources &&
           lhs.size.width == rhs.size.width && lhs.size.height == rhs.size.height &&
           lhs.size.depth == rhs.size.depth && lhs.pitch == rhs.pitch && same_block &&
           lhs.layer_stride == rhs.layer_stride &&
           lhs.maybe_unaligned_layer_stride == rhs.maybe_unaligned_layer_stride &&
           lhs.num_samples == rhs.num_samples && lhs.rescaleable == rhs.rescaleable &&
           lhs.downscaleable == rhs.downscaleable && lhs.forced_flushed == rhs.forced_flushed &&
           lhs.dma_downloaded == rhs.dma_downloaded;
}

bool SameVertexBuffers(const Maxwell& regs, const VertexBuffersBlock& block) {
    bool same = true;
    for (std::size_t index = 0; index < VertexBuffersBlock::Count; ++index) {
        const VertexBuffersBlock::Buffer& range = block.buffers[index];
        const Maxwell::VertexStream& array = regs.vertex_streams[index];
        const GPUVAddr begin = array.Address();
        const GPUVAddr end = regs.vertex_stream_limits[index].Address() + 1;
        const bool enabled = array.enable != 0;
        // A stream enabled at address 0 is no buffer either way
        same &= range.stride == array.stride &&
                (range.address != 0
                     ? enabled && range.address == begin && range.address + range.size == end
                     : !enabled || begin == 0);
    }
    return same;
}

bool SamePrograms(const Maxwell& regs, const ProgramsBlock& block, const ProgramTable& table) {
    const GPUVAddr region{regs.program_region.Address()};
    bool same = true;
    for (std::size_t index = 0; index < ProgramsBlock::Count; ++index) {
        const bool off =
            !regs.IsShaderConfigEnabled(index) ||
            (static_cast<ProgramSlot>(index) == ProgramSlot::Fragment && !regs.rasterize_enable);
        const ProgramHandle program = block.programs[index];
        same &=
            off ? program == 0
                : program != 0 && table.Source(program) ==
                                      ProgramSource{region, region + regs.pipelines[index].offset};
    }
    return same;
}

bool SameTargets(const Maxwell& regs, const TargetsBlock& block) {
    bool same = regs.surface_clip.width == block.render_width &&
                regs.surface_clip.height == block.render_height;
    for (std::size_t index = 0; index < TargetsBlock::MaxColors; ++index) {
        same &= static_cast<std::uint8_t>(regs.rt_control.Map(index)) == block.output_slots[index];
        const Maxwell::RenderTargetConfig& rt = regs.rt[index];
        const TargetsBlock::Surface& surface = block.colors[index];
        const bool is_target = index < regs.rt_control.count && rt.Address() != 0 &&
                               rt.format != Tegra::RenderTargetFormat::NONE;
        if (is_target != (surface.address != 0)) {
            same = false;
        } else if (is_target) {
            const ImageInfo info{surface, true, block.color_samples};
            same &= rt.Address() == surface.address &&
                    (info.type == ImageType::Linear || rt.base_layer == surface.base_layer) &&
                    SameRenderTargetInfo(ColorTarget(rt, regs.anti_alias_samples_mode), info);
        }
    }
    ImageInfo depth;
    GPUVAddr depth_address{};
    if (DepthTargetOf(regs, depth, depth_address) != (block.depth.address != 0)) {
        same = false;
    } else if (block.depth.address != 0) {
        same &= depth_address == block.depth.address &&
                SameRenderTargetInfo(depth, ImageInfo{block.depth, false, block.depth_samples});
    }
    return same;
}

} // namespace

KindMask CompareWithRegisters(const Maxwell& regs, const BlockTypes& blocks,
                              const ProgramTable& program_table) {
    KindMask different = 0;
    const auto check = [&different](bool same, BlockKind kind) {
        different |= same ? KindMask{0} : KindBit(kind);
    };
    check(SameTargets(regs, std::get<TargetsBlock>(blocks)), BlockKind::Targets);
    check(SameVertexBuffers(regs, std::get<VertexBuffersBlock>(blocks)), BlockKind::VertexBuffers);
    check(SamePrograms(regs, std::get<ProgramsBlock>(blocks), program_table), BlockKind::Programs);
    return different;
}

} // namespace VideoCommon::IR
