// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/alignment.h"
#include "common/bit_util.h"
#include <cstdint>
#include "frontend/framebuffer_layout.h"
#include "yuzu_video_core/surface.h"

namespace VideoCore::Capture {

constexpr uint32_t BlockHeight = 4;
constexpr uint32_t BlockDepth = 0;
constexpr uint32_t BppLog2 = 2;

constexpr Surface::PixelFormat PixelFormat = Surface::PixelFormat::B8G8R8A8_UNORM;

constexpr uint32_t LinearWidth = Layout::ScreenUndocked::Width;
constexpr uint32_t LinearHeight = Layout::ScreenUndocked::Height;
constexpr uint32_t LinearDepth = 1U;
constexpr uint32_t BytesPerPixel = 4U;

constexpr uint32_t TiledWidth = LinearWidth;
constexpr uint32_t TiledHeight = Common::AlignUpLog2(LinearHeight, BlockHeight + BlockDepth + BppLog2);
constexpr uint32_t TiledSize = TiledWidth * TiledHeight * (1 << BppLog2);

constexpr Layout::FramebufferLayout Layout{
    .width = LinearWidth,
    .height = LinearHeight,
    .screen = {0, 0, LinearWidth, LinearHeight},
    .is_srgb = false,
};

} // namespace VideoCore::Capture
