// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/alignment.h"
#include "yuzu_common/bit_util.h"
#include "yuzu_common/common_types.h"
#include "frontend/framebuffer_layout.h"
#include "yuzu_video_core/surface.h"

namespace VideoCore::Capture {

constexpr u32 BlockHeight = 4;
constexpr u32 BlockDepth = 0;
constexpr u32 BppLog2 = 2;

constexpr Surface::PixelFormat PixelFormat = Surface::PixelFormat::B8G8R8A8_UNORM;

constexpr u32 LinearWidth = Layout::ScreenUndocked::Width;
constexpr u32 LinearHeight = Layout::ScreenUndocked::Height;
constexpr u32 LinearDepth = 1U;
constexpr u32 BytesPerPixel = 4U;

constexpr u32 TiledWidth = LinearWidth;
constexpr u32 TiledHeight = Common::AlignUpLog2(LinearHeight, BlockHeight + BlockDepth + BppLog2);
constexpr u32 TiledSize = TiledWidth * TiledHeight * (1 << BppLog2);

constexpr Layout::FramebufferLayout Layout{
    .width = LinearWidth,
    .height = LinearHeight,
    .screen = {0, 0, LinearWidth, LinearHeight},
    .is_srgb = false,
};

} // namespace VideoCore::Capture
