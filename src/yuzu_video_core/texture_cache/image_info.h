// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_video_core/engines/fermi_2d.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"
#ifdef NXEMU_GPU_IR
#include "yuzu_video_core/ir/ir_types.h"
#endif

namespace VideoCommon {

using Tegra::Texture::TICEntry;
using VideoCore::Surface::PixelFormat;

struct ImageInfo {
    ImageInfo() = default;
    explicit ImageInfo(const TICEntry& config) noexcept;
    explicit ImageInfo(const Tegra::Engines::Maxwell3D::Regs::RenderTargetConfig& ct,
                       Tegra::Texture::MsaaMode msaa_mode) noexcept;
    explicit ImageInfo(const Tegra::Engines::Maxwell3D::Regs::Zeta& zt,
                       const Tegra::Engines::Maxwell3D::Regs::ZetaSize& zt_size,
                       Tegra::Texture::MsaaMode msaa_mode) noexcept;
    explicit ImageInfo(const Tegra::Engines::Fermi2D::Surface& config) noexcept;
    explicit ImageInfo(const Tegra::DMA::ImageOperand& config) noexcept;
#ifdef NXEMU_GPU_IR
    /// A render target of the GPU IR targets block
    explicit ImageInfo(const VideoCommon::IR::TargetsBlock::Surface& surface, bool is_color,
                       Tegra::Texture::MsaaMode msaa_mode) noexcept;
#endif

    PixelFormat format = PixelFormat::Invalid;
    ImageType type = ImageType::e1D;
    SubresourceExtent resources;
    Extent3D size{1, 1, 1};
    union {
        Extent3D block{0, 0, 0};
        u32 pitch;
    };
    u32 layer_stride = 0;
    u32 maybe_unaligned_layer_stride = 0;
    u32 num_samples = 1;
    u32 tile_width_spacing = 0;
    bool rescaleable = false;
    bool downscaleable = false;
    bool forced_flushed = false;
    bool dma_downloaded = false;
    bool is_sparse = false;
};

#ifdef NXEMU_GPU_IR
/// Same image description: the GPU IR verify mode compares the targets block with the registers
[[nodiscard]] bool SameRenderTargetInfo(const ImageInfo& lhs, const ImageInfo& rhs) noexcept;
#endif

} // namespace VideoCommon
