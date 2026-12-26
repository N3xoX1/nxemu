// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include <array>
#include <cstdint>
#include "yuzu_video_core/textures/texture.h"

namespace Tegra::Texture {

constexpr uint32_t GOB_SIZE_X = 64;
constexpr uint32_t GOB_SIZE_Y = 8;
constexpr uint32_t GOB_SIZE_Z = 1;
constexpr uint32_t GOB_SIZE = GOB_SIZE_X * GOB_SIZE_Y * GOB_SIZE_Z;

constexpr uint32_t GOB_SIZE_X_SHIFT = 6;
constexpr uint32_t GOB_SIZE_Y_SHIFT = 3;
constexpr uint32_t GOB_SIZE_Z_SHIFT = 0;
constexpr uint32_t GOB_SIZE_SHIFT = GOB_SIZE_X_SHIFT + GOB_SIZE_Y_SHIFT + GOB_SIZE_Z_SHIFT;

constexpr uint32_t SWIZZLE_X_BITS = 0b100101111;
constexpr uint32_t SWIZZLE_Y_BITS = 0b011010000;

using SwizzleTable = std::array<std::array<uint32_t, GOB_SIZE_X>, GOB_SIZE_Y>;

/**
 * This table represents the internal swizzle of a gob, in format 16 bytes x 2 sector packing.
 * Calculates the offset of an (x, y) position within a swizzled texture.
 * Taken from the Tegra X1 Technical Reference Manual. pages 1187-1188
 */
constexpr SwizzleTable MakeSwizzleTable() {
    SwizzleTable table{};
    for (uint32_t y = 0; y < table.size(); ++y) {
        for (uint32_t x = 0; x < table[0].size(); ++x) {
            table[y][x] = ((x % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((x % 32) / 16) * 32 +
                          (y % 2) * 16 + (x % 16);
        }
    }
    return table;
}

/// Unswizzles a block linear texture into linear memory.
void UnswizzleTexture(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                      uint32_t width, uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth,
                      uint32_t stride_alignment = 1);

/// Swizzles linear memory into a block linear texture.
void SwizzleTexture(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
                    uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth,
                    uint32_t stride_alignment = 1);

/// This function calculates the correct size of a texture depending if it's tiled or not.
std::size_t CalculateSize(bool tiled, uint32_t bytes_per_pixel, uint32_t width, uint32_t height, uint32_t depth,
                          uint32_t block_height, uint32_t block_depth);

/// Copies an untiled subrectangle into a tiled surface. The extent_y lines are one after another in
/// linear memory; those past the bottom of a slice go on at origin_y of the next one.
void SwizzleSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
                    uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x, uint32_t extent_y,
                    uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear, uint32_t origin_z = 0);

/// Copies a tiled subrectangle into a linear surface, with the lines as in SwizzleSubrect.
void UnswizzleSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                      uint32_t width, uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x,
                      uint32_t extent_y, uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear,
                      uint32_t origin_z = 0);

/// Obtains the offset of the gob for positions 'dst_x' & 'dst_y'
uint64_t GetGOBOffset(uint32_t width, uint32_t height, uint32_t dst_x, uint32_t dst_y, uint32_t block_height,
                 uint32_t bytes_per_pixel);

} // namespace Tegra::Texture
