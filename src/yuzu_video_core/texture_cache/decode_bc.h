// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include <cstdint>
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {

[[nodiscard]] uint32_t ConvertedBytesPerBlock(VideoCore::Surface::PixelFormat pixel_format);

void DecompressBCn(std::span<const uint8_t> input, std::span<uint8_t> output, BufferImageCopy& copy,
                   VideoCore::Surface::PixelFormat pixel_format);

} // namespace VideoCommon
