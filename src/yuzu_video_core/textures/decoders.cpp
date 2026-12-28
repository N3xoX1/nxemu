// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>

#include "common/alignment.h"
#include "common/bit_util.h"
#include <cstdint>
#include "common/div_ceil.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/textures/decoders.h"
#include "yuzu_video_core/textures/unswizzle_workers.h"

namespace Tegra::Texture {
namespace {
// Waking the helpers costs tens of microseconds
constexpr uint64_t MIN_PARALLEL_UNSWIZZLE_SIZE = 512 * 1024;
constexpr uint32_t UNSWIZZLE_PART_SIZE = 128 * 1024;

template <uint32_t mask>
constexpr uint32_t pdep(uint32_t value) {
    uint32_t result = 0;
    uint32_t m = mask;
    for (uint32_t bit = 1; m; bit += bit) {
        if (value & bit)
            result |= m & (~m + 1);
        m &= m - 1;
    }
    return result;
}

template <uint32_t mask, uint32_t incr_amount>
void incrpdep(uint32_t& value) {
    static constexpr uint32_t swizzled_incr = pdep<mask>(incr_amount);
    value = ((value | ~mask) + swizzled_incr) & mask;
}

template <bool TO_LINEAR, uint32_t BYTES_PER_PIXEL>
void SwizzleImpl(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t width, uint32_t height, uint32_t depth,
                 uint32_t block_height, uint32_t block_depth, uint32_t stride) {
    // The origin of the transformation can be configured here, leave it as zero as the current API
    // doesn't expose it.
    static constexpr uint32_t origin_x = 0;
    static constexpr uint32_t origin_y = 0;
    static constexpr uint32_t origin_z = 0;

    // We can configure here a custom pitch
    // As it's not exposed 'width * BYTES_PER_PIXEL' will be the expected pitch.
    const uint32_t pitch = width * BYTES_PER_PIXEL;

    const uint32_t gobs_in_x = Common::DivCeilLog2(stride, GOB_SIZE_X_SHIFT);
    const uint32_t block_size = gobs_in_x << (GOB_SIZE_SHIFT + block_height + block_depth);
    const uint32_t slice_size =
        Common::DivCeilLog2(height, block_height + GOB_SIZE_Y_SHIFT) * block_size;

    const uint32_t block_height_mask = (1U << block_height) - 1;
    const uint32_t block_depth_mask = (1U << block_depth) - 1;
    const uint32_t x_shift = GOB_SIZE_SHIFT + block_height + block_depth;

    if constexpr (BYTES_PER_PIXEL == 16) {
        if (width % 4 == 0) {
            // Four 16-byte sectors cover a GOB row. Adjacent rows share its
            // cache lines, so process each pair before advancing to the next GOB.
            for (uint32_t slice = 0; slice < depth; ++slice) {
                const uint32_t offset_z =
                    (slice >> block_depth) * slice_size +
                    ((slice & block_depth_mask) << (GOB_SIZE_SHIFT + block_height));
                for (uint32_t line = 0; line < height; line += 2) {
                    const uint32_t block_y = line >> GOB_SIZE_Y_SHIFT;
                    const uint32_t offset_y = (block_y >> block_height) * block_size +
                                         ((block_y & block_height_mask) << GOB_SIZE_SHIFT) +
                                         pdep<SWIZZLE_Y_BITS>(line);
                    for (uint32_t gob_x = 0; gob_x < width / 4; ++gob_x) {
                        const uint32_t base = offset_z + offset_y + (gob_x << x_shift);
                        const uint32_t linear = (slice * height + line) * pitch + gob_x * GOB_SIZE_X;
                        const uint32_t rows = line + 1 < height ? 2 : 1;
                        for (uint32_t row = 0; row < rows; ++row) {
                            const uint32_t swizzled = base + row * 16;
                            const uint32_t unswizzled = linear + row * pitch;
                            const auto copy_sector = [&](uint32_t tiled_offset, uint32_t linear_offset) {
                                uint8_t* const dst = &output[TO_LINEAR ? swizzled + tiled_offset
                                                                  : unswizzled + linear_offset];
                                const uint8_t* const src = &input[TO_LINEAR ? unswizzled + linear_offset
                                                                       : swizzled + tiled_offset];
                                std::memcpy(dst, src, 16);
                            };
                            copy_sector(0, 0);
                            copy_sector(32, 16);
                            copy_sector(256, 32);
                            copy_sector(288, 48);
                        }
                    }
                }
            }
            return;
        }
    }

    for (uint32_t slice = 0; slice < depth; ++slice) {
        const uint32_t z = slice + origin_z;
        const uint32_t offset_z = (z >> block_depth) * slice_size +
                             ((z & block_depth_mask) << (GOB_SIZE_SHIFT + block_height));
        for (uint32_t line = 0; line < height; ++line) {
            const uint32_t y = line + origin_y;
            const uint32_t swizzled_y = pdep<SWIZZLE_Y_BITS>(y);

            const uint32_t block_y = y >> GOB_SIZE_Y_SHIFT;
            const uint32_t offset_y = (block_y >> block_height) * block_size +
                                 ((block_y & block_height_mask) << GOB_SIZE_SHIFT);

            uint32_t swizzled_x = pdep<SWIZZLE_X_BITS>(origin_x * BYTES_PER_PIXEL);
            for (uint32_t column = 0; column < width;
                 ++column, incrpdep<SWIZZLE_X_BITS, BYTES_PER_PIXEL>(swizzled_x)) {
                const uint32_t x = (column + origin_x) * BYTES_PER_PIXEL;
                const uint32_t offset_x = (x >> GOB_SIZE_X_SHIFT) << x_shift;

                const uint32_t base_swizzled_offset = offset_z + offset_y + offset_x;
                const uint32_t swizzled_offset = base_swizzled_offset + (swizzled_x | swizzled_y);

                const uint32_t unswizzled_offset =
                    slice * pitch * height + line * pitch + column * BYTES_PER_PIXEL;

                uint8_t* const dst = &output[TO_LINEAR ? swizzled_offset : unswizzled_offset];
                const uint8_t* const src = &input[TO_LINEAR ? unswizzled_offset : swizzled_offset];

                std::memcpy(dst, src, BYTES_PER_PIXEL);
            }
        }
    }
}

template <bool TO_LINEAR, uint32_t BYTES_PER_PIXEL>
void SwizzleSubrectImpl(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t width, uint32_t height,
                        uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x, uint32_t num_lines,
                        uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear, uint32_t origin_z) {
    // We can configure here a custom pitch
    // As it's not exposed 'width * BYTES_PER_PIXEL' will be the expected pitch.
    const uint32_t pitch = pitch_linear;
    const uint32_t stride = Common::AlignUpLog2(width * BYTES_PER_PIXEL, GOB_SIZE_X_SHIFT);

    const uint32_t gobs_in_x = Common::DivCeilLog2(stride, GOB_SIZE_X_SHIFT);
    const uint32_t block_size = gobs_in_x << (GOB_SIZE_SHIFT + block_height + block_depth);
    const uint32_t slice_size =
        Common::DivCeilLog2(height, block_height + GOB_SIZE_Y_SHIFT) * block_size;

    const uint32_t block_height_mask = (1U << block_height) - 1;
    const uint32_t block_depth_mask = (1U << block_depth) - 1;
    const uint32_t x_shift = GOB_SIZE_SHIFT + block_height + block_depth;

    // No line of the surface is at such an origin, and the lines left in a slice would wrap
    if (origin_y >= height || origin_z >= depth) {
        return;
    }
    // Pixels past the last GOB of a row belong to the next blocks, or to nothing after the last ones
    const uint32_t row_pixels = stride / BYTES_PER_PIXEL;
    if (origin_x >= row_pixels) {
        return;
    }
    extent_x = std::min(extent_x, row_pixels - origin_x);

    uint32_t unprocessed_lines = num_lines;
    const uint32_t extent_y = std::min(num_lines, height - origin_y);
    size_t slice_linear = 0;

    for (uint32_t slice = 0; origin_z + slice < depth; ++slice) {
        const uint32_t z = slice + origin_z;
        const uint32_t offset_z = (z >> block_depth) * slice_size +
                             ((z & block_depth_mask) << (GOB_SIZE_SHIFT + block_height));
        const uint32_t lines_in_y = std::min(unprocessed_lines, extent_y);
        for (uint32_t line = 0; line < lines_in_y; ++line) {
            const uint32_t y = line + origin_y;
            const uint32_t swizzled_y = pdep<SWIZZLE_Y_BITS>(y);

            const uint32_t block_y = y >> GOB_SIZE_Y_SHIFT;
            const uint32_t offset_y = (block_y >> block_height) * block_size +
                                 ((block_y & block_height_mask) << GOB_SIZE_SHIFT);

            uint32_t swizzled_x = pdep<SWIZZLE_X_BITS>(origin_x * BYTES_PER_PIXEL);
            for (uint32_t column = 0; column < extent_x;
                 ++column, incrpdep<SWIZZLE_X_BITS, BYTES_PER_PIXEL>(swizzled_x)) {
                const uint32_t x = (column + origin_x) * BYTES_PER_PIXEL;
                const uint32_t offset_x = (x >> GOB_SIZE_X_SHIFT) << x_shift;

                const uint32_t base_swizzled_offset = offset_z + offset_y + offset_x;
                const uint32_t swizzled_offset = base_swizzled_offset + (swizzled_x | swizzled_y);

                const size_t unswizzled_offset =
                    slice_linear + size_t{line} * pitch + column * BYTES_PER_PIXEL;

                uint8_t* const dst = &output[TO_LINEAR ? swizzled_offset : unswizzled_offset];
                const uint8_t* const src = &input[TO_LINEAR ? unswizzled_offset : swizzled_offset];

                std::memcpy(dst, src, BYTES_PER_PIXEL);
            }
        }
        unprocessed_lines -= lines_in_y;
        slice_linear += size_t{lines_in_y} * pitch;
        if (unprocessed_lines == 0) {
            return;
        }
    }
}

template <bool TO_LINEAR>
void Swizzle(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
             uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth, uint32_t stride_alignment) {
    switch (bytes_per_pixel) {
#define BPP_CASE(x)                                                                                \
    case x:                                                                                        \
        return SwizzleImpl<TO_LINEAR, x>(output, input, width, height, depth, block_height,        \
                                         block_depth, stride_alignment);
        BPP_CASE(1)
        BPP_CASE(2)
        BPP_CASE(3)
        BPP_CASE(4)
        BPP_CASE(6)
        BPP_CASE(8)
        BPP_CASE(12)
        BPP_CASE(16)
#undef BPP_CASE
    default:
        ASSERT_MSG(false, "Invalid bytes_per_pixel={}", bytes_per_pixel);
        break;
    }
}

} // Anonymous namespace

void UnswizzleTexture(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                      uint32_t width, uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth,
                      uint32_t stride_alignment) {
    const uint32_t stride = Common::AlignUpLog2(width, stride_alignment) * bytes_per_pixel;
    const uint32_t new_bpp = std::min(4U, static_cast<uint32_t>(std::countr_zero(width * bytes_per_pixel)));
    width = (width * bytes_per_pixel) >> new_bpp;
    bytes_per_pixel = 1U << new_bpp;
    if (UnswizzleWorkers* const workers = UnswizzleWorkers::Current();
        workers != nullptr && depth == 1 &&
        uint64_t{width} * bytes_per_pixel * height >= MIN_PARALLEL_UNSWIZZLE_SIZE) {
        // Split between rows of blocks, which are contiguous in both layouts
        const uint32_t pitch = width * bytes_per_pixel;
        const uint32_t block_lines_log2 = GOB_SIZE_Y_SHIFT + block_height;
        const uint64_t block_row_size = uint64_t{Common::DivCeilLog2(stride, GOB_SIZE_X_SHIFT)}
                                   << (GOB_SIZE_SHIFT + block_height + block_depth);
        const uint32_t block_rows = Common::DivCeilLog2(height, block_lines_log2);
        const uint32_t rows_per_part = std::max(
            1U, UNSWIZZLE_PART_SIZE / std::max(1U, pitch << block_lines_log2));
        const auto unswizzle_part = [&](uint32_t part) {
            const uint32_t first_row = part * rows_per_part;
            const uint32_t first_line = first_row << block_lines_log2;
            const uint32_t num_lines = std::min(rows_per_part << block_lines_log2, height - first_line);
            Swizzle<false>(output.subspan(uint64_t{first_line} * pitch),
                           input.subspan(first_row * block_row_size), bytes_per_pixel, width,
                           num_lines, 1, block_height, block_depth, stride);
        };
        workers->Run(Common::DivCeil(block_rows, rows_per_part), unswizzle_part);
        return;
    }
    Swizzle<false>(output, input, bytes_per_pixel, width, height, depth, block_height, block_depth,
                   stride);
}

void SwizzleTexture(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
                    uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth,
                    uint32_t stride_alignment) {
    const uint32_t stride = Common::AlignUpLog2(width, stride_alignment) * bytes_per_pixel;
    const uint32_t new_bpp = std::min(4U, static_cast<uint32_t>(std::countr_zero(width * bytes_per_pixel)));
    width = (width * bytes_per_pixel) >> new_bpp;
    bytes_per_pixel = 1U << new_bpp;
    Swizzle<true>(output, input, bytes_per_pixel, width, height, depth, block_height, block_depth,
                  stride);
}

void SwizzleSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
                    uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x, uint32_t extent_y,
                    uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear, uint32_t origin_z) {
    switch (bytes_per_pixel) {
#define BPP_CASE(x)                                                                                \
    case x:                                                                                        \
        return SwizzleSubrectImpl<true, x>(output, input, width, height, depth, origin_x,          \
                                           origin_y, extent_x, extent_y, block_height,             \
                                           block_depth, pitch_linear, origin_z);
        BPP_CASE(1)
        BPP_CASE(2)
        BPP_CASE(3)
        BPP_CASE(4)
        BPP_CASE(6)
        BPP_CASE(8)
        BPP_CASE(12)
        BPP_CASE(16)
#undef BPP_CASE
    default:
        ASSERT_MSG(false, "Invalid bytes_per_pixel={}", bytes_per_pixel);
        break;
    }
}

void UnswizzleSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                      uint32_t width, uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x,
                      uint32_t extent_y, uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear,
                      uint32_t origin_z) {
    switch (bytes_per_pixel) {
#define BPP_CASE(x)                                                                                \
    case x:                                                                                        \
        return SwizzleSubrectImpl<false, x>(output, input, width, height, depth, origin_x,         \
                                            origin_y, extent_x, extent_y, block_height,            \
                                            block_depth, pitch_linear, origin_z);
        BPP_CASE(1)
        BPP_CASE(2)
        BPP_CASE(3)
        BPP_CASE(4)
        BPP_CASE(6)
        BPP_CASE(8)
        BPP_CASE(12)
        BPP_CASE(16)
#undef BPP_CASE
    default:
        ASSERT_MSG(false, "Invalid bytes_per_pixel={}", bytes_per_pixel);
        break;
    }
}

std::size_t CalculateSize(bool tiled, uint32_t bytes_per_pixel, uint32_t width, uint32_t height, uint32_t depth,
                          uint32_t block_height, uint32_t block_depth) {
    if (tiled) {
        const size_t aligned_width = Common::AlignUpLog2(width * bytes_per_pixel, GOB_SIZE_X_SHIFT);
        const size_t aligned_height = Common::AlignUpLog2(height, GOB_SIZE_Y_SHIFT + block_height);
        const size_t aligned_depth = Common::AlignUpLog2(depth, GOB_SIZE_Z_SHIFT + block_depth);
        return aligned_width * aligned_height * aligned_depth;
    } else {
        return size_t{width} * height * depth * bytes_per_pixel;
    }
}

uint64_t GetGOBOffset(uint32_t width, uint32_t height, uint32_t dst_x, uint32_t dst_y, uint32_t block_height,
                 uint32_t bytes_per_pixel) {
    const uint32_t gobs_in_block = 1 << block_height;
    const uint32_t y_blocks = GOB_SIZE_Y << block_height;
    const uint32_t x_per_gob = GOB_SIZE_X / bytes_per_pixel;
    const uint32_t x_blocks = Common::DivCeil(width, x_per_gob);
    const uint32_t block_size = GOB_SIZE * gobs_in_block;
    const uint32_t stride = block_size * x_blocks;
    const uint32_t base = (dst_y / y_blocks) * stride + (dst_x / x_per_gob) * block_size;
    const uint32_t relative_y = dst_y % y_blocks;
    return base + (relative_y / GOB_SIZE_Y) * GOB_SIZE;
}

} // namespace Tegra::Texture
