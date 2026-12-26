// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>

#include <cstdint>
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {

[[nodiscard]] bool IsPixelFormatExpanded(VideoCore::Surface::PixelFormat format);
[[nodiscard]] uint32_t ExpandedBytesPerTexel(VideoCore::Surface::PixelFormat format);

void ExpandPixelFormat(std::span<const uint8_t> input, std::span<uint8_t> output,
                       const BufferImageCopy& copy, VideoCore::Surface::PixelFormat format);

} // namespace VideoCommon
