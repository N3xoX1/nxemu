// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/textures/texture.h"
#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon {

using Tegra::Texture::TICEntry;
using VideoCore::Surface::PixelFormat;

/// Images taller than these can be scaled up, or down
inline constexpr uint32_t RescaleHeightThreshold = 288;
inline constexpr uint32_t DownscaleHeightThreshold = 512;

struct ImageInfo {
    ImageInfo() = default;
    explicit ImageInfo(const TICEntry& config) noexcept;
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
    bool all_view_formats = false;
};

} // namespace VideoCommon
