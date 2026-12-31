// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <nxemu-module-spec/video.h>

#include "common/alignment.h"
#include <cstdint>

namespace Service::Switch2 {

struct DecoderImageLayout {
    VideoStreamImage image;
    uint64_t size;
};

// The preference of a video decoder's output image: a layout code at word 1 and (width - 1) |
// (height - 1) << 16 at word 2. The system picks the layout and describes it with gsv 961: here rows
// in order, with NV12's chroma plane below its luma plane.
inline DecoderImageLayout CalculateDecoderImageLayout(const uint32_t* preference) {
    constexpr uint64_t PITCH_ALIGNMENT = 64;
    constexpr uint64_t BLOCK_ROWS = 128;

    DecoderImageLayout layout{};
    VideoStreamImage& image = layout.image;
    switch (preference[1]) {
    case 1:
    case 4:
        image.format = VideoStreamFormat::Nv12;
        break;
    case 2:
    case 5:
        image.format = VideoStreamFormat::Bgra8;
        break;
    default:
        image.format = VideoStreamFormat::Rgba8;
        break;
    }
    const bool is_nv12 = image.format == VideoStreamFormat::Nv12;
    image.width = (preference[2] & 0xFFFF) + 1;
    image.height = (preference[2] >> 16) + 1;
    image.pitch = Common::AlignUp(uint64_t{image.width} * (is_nv12 ? 1 : 4), PITCH_ALIGNMENT);
    image.chromaOffset = image.pitch * Common::AlignUp(uint64_t{image.height}, BLOCK_ROWS);
    layout.size = image.chromaOffset;
    if (is_nv12) {
        layout.size += image.pitch * Common::AlignUp((uint64_t{image.height} + 1) / 2, BLOCK_ROWS);
    }
    return layout;
}

} // namespace Service::Switch2
