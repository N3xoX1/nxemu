// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/switch2.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon {

using Tegra::Texture::TICEntry;
using VideoCore::Surface::PixelFormat;

/// Switch 2 descriptors address the layer they view: their layer base is not a layer to skip.
inline TICEntry TextureViewHeader(TICEntry entry) {
    if (Tegra::IsSwitch2Gpu()) {
        entry.layer_base_0_2.Assign(0);
        entry.layer_base_3_7.Assign(0);
        entry.layer_base_8_10.Assign(0);
    }
    return entry;
}

struct ImageInfo {
    ImageInfo() = default;
    explicit ImageInfo(const TICEntry& config) noexcept;
    explicit ImageInfo(const Tegra::Engines::Maxwell3D::Regs::RenderTargetConfig& ct,
                       Tegra::Texture::MsaaMode msaa_mode) noexcept;
    explicit ImageInfo(const Tegra::Engines::Maxwell3D::Regs::Zeta& zt,
                       const Tegra::Engines::Maxwell3D::Regs::ZetaSize& zt_size,
                       Tegra::Texture::MsaaMode msaa_mode) noexcept;
    explicit ImageInfo(const VideoCommon::IR::BlitSurface& config) noexcept;
    explicit ImageInfo(const VideoCommon::IR::ImageOperand& config) noexcept;
    /// A render target of the GPU IR targets block
    explicit ImageInfo(const VideoCommon::IR::TargetsBlock::Surface& surface, bool is_color,
                       uint32_t samples) noexcept;

    PixelFormat format = PixelFormat::Invalid;
    ImageType type = ImageType::e1D;
    SubresourceExtent resources;
    Extent3D size{1, 1, 1};
    union {
        Extent3D block{0, 0, 0};
        uint32_t pitch;
    };
    uint32_t layer_stride = 0;
    uint32_t maybe_unaligned_layer_stride = 0;
    uint32_t num_samples = 1;
    uint32_t tile_width_spacing = 0;
    bool rescaleable = false;
    bool downscaleable = false;
    bool forced_flushed = false;
    bool dma_downloaded = false;
    bool is_sparse = false;
};

/// Same image description: the GPU IR verify mode compares the targets block with the registers
[[nodiscard]] bool SameRenderTargetInfo(const ImageInfo& lhs, const ImageInfo& rhs) noexcept;

} // namespace VideoCommon
