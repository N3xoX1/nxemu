// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <span>
#include <cstdint>

namespace Tegra::Texture {

// Publish only a byte range of a single-layer, single-mip 2D block-linear image.
// Output aliases that range, not the complete tiled allocation. Padding is preserved.
inline void Swizzle2DRange(std::span<uint8_t> output, std::span<const uint8_t> input,
                           uint32_t row_bytes, uint32_t height, uint32_t block_height, uint64_t first_byte) {
    if (output.empty() || row_bytes == 0 || height == 0) return;
    const uint64_t gobs_x = (uint64_t{row_bytes} + 63) / 64;
    const uint64_t column_bytes = 512ULL << block_height;
    const uint64_t block_bytes = gobs_x * column_bytes;
    const uint64_t end = first_byte + output.size();
    for (uint64_t gob = first_byte & ~uint64_t{511}; gob < end; gob += 512) {
        const uint64_t block_y = gob / block_bytes;
        const uint64_t in_block = gob % block_bytes;
        const uint64_t x_base = (in_block / column_bytes) * 64;
        const uint64_t y_base = (block_y << (block_height + 3)) + (in_block % column_bytes) / 512 * 8;
        if (x_base >= row_bytes || y_base >= height) continue;
        for (uint64_t y = 0; y < 8 && y_base + y < height; ++y) {
            for (uint64_t x = 0; x < 64 && x_base + x < row_bytes; x += 16) {
                const uint64_t tiled = gob + (x / 32) * 256 + (y / 2) * 64 +
                                  ((x % 32) / 16) * 32 + (y % 2) * 16;
                const uint64_t lo = std::max(tiled, first_byte);
                const uint64_t hi = std::min({tiled + 16, tiled + row_bytes - x_base - x, end});
                if (lo >= hi) continue;
                const uint64_t linear = (y_base + y) * row_bytes + x_base + x + lo - tiled;
                std::memcpy(output.data() + lo - first_byte, input.data() + linear, hi - lo);
            }
        }
    }
}

} // namespace Tegra::Texture
