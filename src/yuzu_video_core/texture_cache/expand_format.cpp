// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>

#include "yuzu_video_core/texture_cache/expand_format.h"

namespace VideoCommon {

namespace {

using VideoCore::Surface::PixelFormat;

[[nodiscard]] uint64_t TexelCount(const BufferImageCopy& copy) {
    return static_cast<uint64_t>(copy.image_extent.width) * copy.image_extent.height *
           copy.image_extent.depth * copy.image_subresource.num_layers;
}

[[nodiscard]] constexpr uint8_t Widen4To8(uint8_t nibble) {
    return static_cast<uint8_t>((nibble << 4) | nibble);
}

/// G4R4_UNORM _> R8G8_UNORM.
void ExpandG4R4(std::span<const uint8_t> input, std::span<uint8_t> output, uint64_t texels) {
    for (uint64_t i = 0; i < texels; ++i) {
        const uint8_t packed = input[i];
        output[i * 2 + 0] = Widen4To8(static_cast<uint8_t>(packed & 0xF));
        output[i * 2 + 1] = Widen4To8(static_cast<uint8_t>(packed >> 4));
    }
}

/// R32G32B32_FLOAT -> R32G32B32A32_FLOAT.
void ExpandR32G32B32(std::span<const uint8_t> input, std::span<uint8_t> output, uint64_t texels) {
    static constexpr float ONE = 1.0f;
    for (uint64_t i = 0; i < texels; ++i) {
        std::memcpy(output.data() + i * 16, input.data() + i * 12, 12);
        std::memcpy(output.data() + i * 16 + 12, &ONE, sizeof(ONE));
    }
}

} // Anonymous namespace

bool IsPixelFormatExpanded(PixelFormat format) {
    switch (format) {
    case PixelFormat::G4R4_UNORM:
    case PixelFormat::R32G32B32_FLOAT:
        return true;
    default:
        return false;
    }
}

uint32_t ExpandedBytesPerTexel(PixelFormat format) {
    switch (format) {
    case PixelFormat::G4R4_UNORM:
        return 2;
    case PixelFormat::R32G32B32_FLOAT:
        return 16;
    default:
        return 0;
    }
}

void ExpandPixelFormat(std::span<const uint8_t> input, std::span<uint8_t> output,
                       const BufferImageCopy& copy, PixelFormat format) {
    const uint64_t texels = TexelCount(copy);
    if (texels == 0) {
        return;
    }
    const uint64_t in_bytes = texels * (format == PixelFormat::G4R4_UNORM ? 1 : 12);
    const uint64_t out_bytes = texels * ExpandedBytesPerTexel(format);
    if (input.size_bytes() < in_bytes || output.size_bytes() < out_bytes) {
        return;
    }

    switch (format) {
    case PixelFormat::G4R4_UNORM:
        ExpandG4R4(input, output, texels);
        break;
    case PixelFormat::R32G32B32_FLOAT:
        ExpandR32G32B32(input, output, texels);
        break;
    default:
        break;
    }
}

} // namespace VideoCommon
