// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>
#include <type_traits>

#include "common/alignment.h"
#include "common/bit_util.h"
#include <cstdint>
#include "common/div_ceil.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/textures/decoders.h"
#include "yuzu_video_core/textures/unswizzle_workers.h"
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include "yuzu_video_core/textures/swizzle_x64.h"
#endif

namespace Tegra::Texture {
namespace {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
template <bool TO_TILED>
inline void CopyNeonGob(uint8_t* output, const uint8_t* input, size_t tiled, size_t linear,
                        size_t pitch, uint32_t count, uint32_t x_shift) {
    for (uint32_t gob = 0; gob < count; ++gob) {
        for (uint32_t row = 0; row < 8; row += 2) {
            const size_t t0 = tiled + row * 32;
            const size_t t1 = t0 + 256;
            const size_t l0 = linear + row * pitch;
            const size_t l1 = l0 + pitch;
#if defined(__aarch64__) && !defined(_MSC_VER)
            if constexpr (TO_TILED) {
                const uint8x16x4_t a = vld1q_u8_x4(input + l0);
                const uint8x16x4_t b = vld1q_u8_x4(input + l1);
                const uint8x16x4_t out0{{a.val[0], b.val[0], a.val[1], b.val[1]}};
                const uint8x16x4_t out1{{a.val[2], b.val[2], a.val[3], b.val[3]}};
                vst1q_u8_x4(output + t0, out0);
                vst1q_u8_x4(output + t1, out1);
            } else {
                const uint8x16x4_t in0 = vld1q_u8_x4(input + t0);
                const uint8x16x4_t in1 = vld1q_u8_x4(input + t1);
                const uint8x16x4_t out_l0{{in0.val[0], in0.val[2], in1.val[0], in1.val[2]}};
                const uint8x16x4_t out_l1{{in0.val[1], in0.val[3], in1.val[1], in1.val[3]}};
                vst1q_u8_x4(output + l0, out_l0);
                vst1q_u8_x4(output + l1, out_l1);
            }
#else
            if constexpr (TO_TILED) {
                const uint8x16_t a0 = vld1q_u8(input + l0 + 0);
                const uint8x16_t a1 = vld1q_u8(input + l0 + 16);
                const uint8x16_t a2 = vld1q_u8(input + l0 + 32);
                const uint8x16_t a3 = vld1q_u8(input + l0 + 48);
                const uint8x16_t b0 = vld1q_u8(input + l1 + 0);
                const uint8x16_t b1 = vld1q_u8(input + l1 + 16);
                const uint8x16_t b2 = vld1q_u8(input + l1 + 32);
                const uint8x16_t b3 = vld1q_u8(input + l1 + 48);
                vst1q_u8(output + t0 + 0, a0);
                vst1q_u8(output + t0 + 16, b0);
                vst1q_u8(output + t0 + 32, a1);
                vst1q_u8(output + t0 + 48, b1);
                vst1q_u8(output + t1 + 0, a2);
                vst1q_u8(output + t1 + 16, b2);
                vst1q_u8(output + t1 + 32, a3);
                vst1q_u8(output + t1 + 48, b3);
            } else {
                const uint8x16_t a0 = vld1q_u8(input + t0 + 0);
                const uint8x16_t b0 = vld1q_u8(input + t0 + 16);
                const uint8x16_t a1 = vld1q_u8(input + t0 + 32);
                const uint8x16_t b1 = vld1q_u8(input + t0 + 48);
                const uint8x16_t a2 = vld1q_u8(input + t1 + 0);
                const uint8x16_t b2 = vld1q_u8(input + t1 + 16);
                const uint8x16_t a3 = vld1q_u8(input + t1 + 32);
                const uint8x16_t b3 = vld1q_u8(input + t1 + 48);
                vst1q_u8(output + l0 + 0, a0);
                vst1q_u8(output + l0 + 16, a1);
                vst1q_u8(output + l0 + 32, a2);
                vst1q_u8(output + l0 + 48, a3);
                vst1q_u8(output + l1 + 0, b0);
                vst1q_u8(output + l1 + 16, b1);
                vst1q_u8(output + l1 + 32, b2);
                vst1q_u8(output + l1 + 48, b3);
            }
#endif
        }
        tiled += size_t{1} << x_shift;
        linear += 64;
    }
}
#endif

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

// A row of a GOB is four sectors of 16 contiguous bytes, at these offsets from its first one.
constexpr uint32_t SECTOR_SIZE = 16;
constexpr std::array<uint32_t, GOB_SIZE_X / SECTOR_SIZE> SECTOR_OFFSETS{
    pdep<SWIZZLE_X_BITS>(0), pdep<SWIZZLE_X_BITS>(16), pdep<SWIZZLE_X_BITS>(32),
    pdep<SWIZZLE_X_BITS>(48)};

constexpr std::array<uint32_t, GOB_SIZE_Y> ROW_OFFSETS{
    pdep<SWIZZLE_Y_BITS>(0), pdep<SWIZZLE_Y_BITS>(1), pdep<SWIZZLE_Y_BITS>(2),
    pdep<SWIZZLE_Y_BITS>(3), pdep<SWIZZLE_Y_BITS>(4), pdep<SWIZZLE_Y_BITS>(5),
    pdep<SWIZZLE_Y_BITS>(6), pdep<SWIZZLE_Y_BITS>(7)};

template <bool TO_LINEAR, uint32_t SIZE>
void CopySector(std::conditional_t<TO_LINEAR, uint8_t, const uint8_t>* tiled,
                std::conditional_t<TO_LINEAR, const uint8_t, uint8_t>* linear) {
    if constexpr (TO_LINEAR) {
        std::memcpy(tiled, linear, SIZE);
    } else {
        std::memcpy(linear, tiled, SIZE);
    }
}

/// Copies between a whole row of a GOB and 64 bytes of linear memory.
template <bool TO_LINEAR, typename Tiled, typename Linear>
void CopyGobRow(Tiled* tiled, Linear* linear) {
    CopySector<TO_LINEAR, SECTOR_SIZE>(tiled + SECTOR_OFFSETS[0], linear);
    CopySector<TO_LINEAR, SECTOR_SIZE>(tiled + SECTOR_OFFSETS[1], linear + SECTOR_SIZE);
    CopySector<TO_LINEAR, SECTOR_SIZE>(tiled + SECTOR_OFFSETS[2], linear + 2 * SECTOR_SIZE);
    CopySector<TO_LINEAR, SECTOR_SIZE>(tiled + SECTOR_OFFSETS[3], linear + 3 * SECTOR_SIZE);
}

/// Copies between the bytes [begin, end) of a row of a GOB and linear memory.
template <bool TO_LINEAR, typename Tiled, typename Linear>
void CopyGobRowPart(Tiled* tiled, Linear* linear, uint32_t begin, uint32_t end) {
    while (begin < end) {
        const uint32_t in_sector = begin % SECTOR_SIZE;
        Tiled* const src = tiled + SECTOR_OFFSETS[begin / SECTOR_SIZE] + in_sector;
        // The largest power of two that stays in the sector and in the range
        const uint32_t size = std::min(std::bit_floor(end - begin),
                                       in_sector == 0 ? SECTOR_SIZE : in_sector & (0U - in_sector));
        switch (size) {
        case 1:
            CopySector<TO_LINEAR, 1>(src, linear);
            break;
        case 2:
            CopySector<TO_LINEAR, 2>(src, linear);
            break;
        case 4:
            CopySector<TO_LINEAR, 4>(src, linear);
            break;
        case 8:
            CopySector<TO_LINEAR, 8>(src, linear);
            break;
        default:
            CopySector<TO_LINEAR, SECTOR_SIZE>(src, linear);
            break;
        }
        begin += size;
        linear += size;
    }
}

/// Splits the bytes [begin, end) of a row between GOBs. Calls part(gob, begin, end) for the GOBs
/// it covers in part and whole(gob) for the others.
template <typename Whole, typename Part>
void ForEachGob(uint32_t begin, uint32_t end, Whole&& whole, Part&& part) {
    uint32_t gob = begin / GOB_SIZE_X;
    const uint32_t last_gob = end / GOB_SIZE_X;
    if (begin % GOB_SIZE_X != 0) {
        part(gob, begin % GOB_SIZE_X, std::min(end - gob * GOB_SIZE_X, GOB_SIZE_X));
        ++gob;
    }
    for (; gob < last_gob; ++gob) {
        whole(gob);
    }
    if (gob == last_gob && end % GOB_SIZE_X != 0) {
        part(gob, 0, end % GOB_SIZE_X);
    }
}

/// Copies `count` whole GOBs of one row of GOBs, from the given offsets on.
using GobKernel = void (*)(uint8_t* output, const uint8_t* input, size_t tiled, size_t linear,
                           size_t pitch, uint32_t count, uint32_t x_shift);

/// The kernel for the SIMD registers of the host, or null where CopyGobRow already uses them.
template <bool TO_LINEAR>
GobKernel SelectGobKernel() {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    return CopyNeonGob<TO_LINEAR>;
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    static const X64::Kernel kernel = X64::SelectKernel();
    switch (kernel) {
    case X64::Kernel::Avx512:
        return X64::CopyAvx512<TO_LINEAR>;
    case X64::Kernel::Avx2:
        return X64::CopyAvx2<TO_LINEAR>;
    default:
        return nullptr;
    }
#else
    return nullptr;
#endif
}

/// Copies the bytes [x_begin, x_end) of the rows [y_begin, y_end) of a slice, line by line.
template <bool TO_LINEAR, typename Tiled, typename Linear>
void CopySliceLines(Tiled* tiled, Linear* linear, uint32_t pitch, uint32_t x_begin, uint32_t x_end,
               uint32_t y_begin, uint32_t y_end, uint32_t block_height, uint32_t block_size, uint32_t x_shift) {
    if (x_begin >= x_end) {
        return;
    }
    const uint32_t block_lines = GOB_SIZE_Y << block_height;
    const auto line_offset = [&](uint32_t y) {
        return (y / block_lines) * block_size +
               ((y % block_lines) >> GOB_SIZE_Y_SHIFT << GOB_SIZE_SHIFT) + ROW_OFFSETS[y % GOB_SIZE_Y];
    };
    if constexpr (TO_LINEAR) {
        // The writes go to the GOBs: fill each column of GOBs before the next one.
        for (uint32_t y = y_begin; y < y_end;) {
            const uint32_t next = std::min(y_end, (y / block_lines + 1) * block_lines);
            Linear* const lines = linear + (y - y_begin) * pitch;
            ForEachGob(
                x_begin, x_end,
                [&](uint32_t gob) {
                    Tiled* const dst = tiled + (gob << x_shift);
                    Linear* src = lines + (gob * GOB_SIZE_X - x_begin);
                    for (uint32_t line = y; line < next; ++line, src += pitch) {
                        CopyGobRow<TO_LINEAR>(dst + line_offset(line), src);
                    }
                },
                [&](uint32_t gob, uint32_t begin, uint32_t end) {
                    Tiled* const dst = tiled + (gob << x_shift);
                    Linear* src = lines + (gob * GOB_SIZE_X + begin - x_begin);
                    for (uint32_t line = y; line < next; ++line, src += pitch) {
                        CopyGobRowPart<TO_LINEAR>(dst + line_offset(line), src, begin, end);
                    }
                });
            y = next;
        }
    } else {
        for (uint32_t y = y_begin; y < y_end;) {
            Tiled* const src = tiled + line_offset(y);
            Linear* const dst = linear + (y - y_begin) * pitch;
            if (y % 2 == 0 && y + 1 < y_end) {
                // These two rows share the cache lines of the GOBs.
                ForEachGob(
                    x_begin, x_end,
                    [&](uint32_t gob) {
                        Linear* const row = dst + (gob * GOB_SIZE_X - x_begin);
                        CopyGobRow<TO_LINEAR>(src + (gob << x_shift), row);
                        CopyGobRow<TO_LINEAR>(src + (gob << x_shift) + ROW_OFFSETS[1], row + pitch);
                    },
                    [&](uint32_t gob, uint32_t begin, uint32_t end) {
                        Linear* const row = dst + (gob * GOB_SIZE_X + begin - x_begin);
                        CopyGobRowPart<TO_LINEAR>(src + (gob << x_shift), row, begin, end);
                        CopyGobRowPart<TO_LINEAR>(src + (gob << x_shift) + ROW_OFFSETS[1], row + pitch,
                                                  begin, end);
                    });
                y += 2;
                continue;
            }
            ForEachGob(
                x_begin, x_end,
                [&](uint32_t gob) {
                    CopyGobRow<TO_LINEAR>(src + (gob << x_shift), dst + (gob * GOB_SIZE_X - x_begin));
                },
                [&](uint32_t gob, uint32_t begin, uint32_t end) {
                    CopyGobRowPart<TO_LINEAR>(src + (gob << x_shift),
                                              dst + (gob * GOB_SIZE_X + begin - x_begin), begin, end);
                });
            ++y;
        }
    }
}

/// Copies the bytes [x_begin, x_end) of the rows [y_begin, y_end) of a slice.
template <bool TO_LINEAR, typename Tiled, typename Linear>
void CopySlice(Tiled* tiled, Linear* linear, uint32_t pitch, uint32_t x_begin, uint32_t x_end,
               uint32_t y_begin, uint32_t y_end, uint32_t block_height, uint32_t block_size, uint32_t x_shift) {
    if constexpr (!TO_LINEAR) {
        if (pitch < x_end - x_begin) {
            // The rows overlap in linear memory: each one has to be written after the one before.
            for (uint32_t y = y_begin; y < y_end; ++y) {
                CopySliceLines<TO_LINEAR>(tiled, linear + size_t{y - y_begin} * pitch, pitch, x_begin,
                                          x_end, y, y + 1, block_height, block_size, x_shift);
            }
            return;
        }
    }
    const auto copy_lines = [&](uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
        if (x0 < x1 && y0 < y1) {
            CopySliceLines<TO_LINEAR>(tiled, linear + size_t{y0 - y_begin} * pitch + (x0 - x_begin),
                                      pitch, x0, x1, y0, y1, block_height, block_size, x_shift);
        }
    };
    // The whole GOBs go to the kernel, the lines and columns around them are copied by line.
    const uint32_t gob_begin = Common::DivCeilLog2(x_begin, GOB_SIZE_X_SHIFT);
    const uint32_t gob_end = x_end >> GOB_SIZE_X_SHIFT;
    const uint32_t row_begin = Common::DivCeilLog2(y_begin, GOB_SIZE_Y_SHIFT);
    const uint32_t row_end = y_end >> GOB_SIZE_Y_SHIFT;
    const GobKernel kernel = SelectGobKernel<TO_LINEAR>();
    if (kernel == nullptr || gob_begin >= gob_end || row_begin >= row_end) {
        copy_lines(x_begin, x_end, y_begin, y_end);
        return;
    }
    const uint32_t block_height_mask = (1U << block_height) - 1;
    const uint32_t x_inner = gob_begin << GOB_SIZE_X_SHIFT;
    const uint32_t x_outer = gob_end << GOB_SIZE_X_SHIFT;
    copy_lines(x_begin, x_end, y_begin, row_begin << GOB_SIZE_Y_SHIFT);
    for (uint32_t row = row_begin; row < row_end; ++row) {
        const uint32_t y = row << GOB_SIZE_Y_SHIFT;
        const size_t tiled_offset = size_t{row >> block_height} * block_size +
                                    ((row & block_height_mask) << GOB_SIZE_SHIFT) +
                                    (size_t{gob_begin} << x_shift);
        const size_t linear_offset = size_t{y - y_begin} * pitch + (x_inner - x_begin);
        copy_lines(x_begin, x_inner, y, y + GOB_SIZE_Y);
        if constexpr (TO_LINEAR) {
            kernel(tiled, linear, tiled_offset, linear_offset, pitch, gob_end - gob_begin, x_shift);
        } else {
            kernel(linear, tiled, tiled_offset, linear_offset, pitch, gob_end - gob_begin, x_shift);
        }
        copy_lines(x_outer, x_end, y, y + GOB_SIZE_Y);
    }
    copy_lines(x_begin, x_end, row_end << GOB_SIZE_Y_SHIFT, y_end);
}

/// `pitch` is the size in bytes of a row of the image, without padding.
template <bool TO_LINEAR>
void SwizzleImpl(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t pitch, uint32_t height, uint32_t depth,
                 uint32_t block_height, uint32_t block_depth, uint32_t stride) {
    const uint32_t gobs_in_x = Common::DivCeilLog2(stride, GOB_SIZE_X_SHIFT);
    const uint32_t x_shift = GOB_SIZE_SHIFT + block_height + block_depth;
    const uint32_t block_size = gobs_in_x << x_shift;
    const uint32_t slice_size =
        Common::DivCeilLog2(height, block_height + GOB_SIZE_Y_SHIFT) * block_size;
    const uint32_t block_depth_mask = (1U << block_depth) - 1;

    for (uint32_t slice = 0; slice < depth; ++slice) {
        const uint32_t tiled = (slice >> block_depth) * slice_size +
                          ((slice & block_depth_mask) << (GOB_SIZE_SHIFT + block_height));
        const uint32_t linear = slice * pitch * height;
        if constexpr (TO_LINEAR) {
            CopySlice<true>(output.data() + tiled, input.data() + linear, pitch, 0, pitch, 0, height,
                            block_height, block_size, x_shift);
        } else {
            CopySlice<false>(input.data() + tiled, output.data() + linear, pitch, 0, pitch, 0, height,
                             block_height, block_size, x_shift);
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
        if constexpr (std::has_single_bit(BYTES_PER_PIXEL)) {
            const uint32_t x_begin = origin_x * BYTES_PER_PIXEL;
            const uint32_t x_end = x_begin + extent_x * BYTES_PER_PIXEL;
            if constexpr (TO_LINEAR) {
                CopySlice<true>(output.data() + offset_z, input.data() + slice_linear, pitch, x_begin, x_end,
                                origin_y, origin_y + lines_in_y, block_height, block_size, x_shift);
            } else {
                CopySlice<false>(input.data() + offset_z, output.data() + slice_linear, pitch, x_begin, x_end,
                                 origin_y, origin_y + lines_in_y, block_height, block_size, x_shift);
            }
            unprocessed_lines -= lines_in_y;
            slice_linear += size_t{lines_in_y} * pitch;
            if (unprocessed_lines == 0) {
                return;
            }
            continue;
        }
        // Pixels of 3, 6 or 12 bytes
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

} // Anonymous namespace

void UnswizzleTexture(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                      uint32_t width, uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth,
                      uint32_t stride_alignment) {
    const uint32_t stride = Common::AlignUpLog2(width, stride_alignment) * bytes_per_pixel;
    const uint32_t pitch = width * bytes_per_pixel;
    if (UnswizzleWorkers* const workers = UnswizzleWorkers::Current();
        workers != nullptr && uint64_t{pitch} * height * depth >= MIN_PARALLEL_UNSWIZZLE_SIZE) {
        if (depth > 1) {
            // Split between groups of slices that share their blocks: contiguous in both layouts
            const uint32_t groups = Common::DivCeilLog2(depth, block_depth);
            if (groups > 1) {
                const uint64_t group_size =
                    uint64_t{Common::DivCeilLog2(stride, GOB_SIZE_X_SHIFT)} *
                    Common::DivCeilLog2(height, block_height + GOB_SIZE_Y_SHIFT)
                    << (GOB_SIZE_SHIFT + block_height + block_depth);
                const uint64_t slice_bytes = uint64_t{pitch} * height;
                const uint32_t groups_per_part = static_cast<uint32_t>(
                    std::max<uint64_t>(1, UNSWIZZLE_PART_SIZE / (slice_bytes << block_depth)));
                const auto unswizzle_part = [&](uint32_t part) {
                    const uint32_t first_group = part * groups_per_part;
                    const uint32_t first_slice = first_group << block_depth;
                    const uint32_t num_slices =
                        std::min(groups_per_part << block_depth, depth - first_slice);
                    SwizzleImpl<false>(output.subspan(first_slice * slice_bytes),
                                       input.subspan(first_group * group_size), pitch, height,
                                       num_slices, block_height, block_depth, stride);
                };
                workers->Run(Common::DivCeil(groups, groups_per_part), unswizzle_part);
                return;
            }
            SwizzleImpl<false>(output, input, pitch, height, depth, block_height, block_depth,
                               stride);
            return;
        }
        // Split between rows of blocks, which are contiguous in both layouts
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
            SwizzleImpl<false>(output.subspan(uint64_t{first_line} * pitch),
                               input.subspan(first_row * block_row_size), pitch, num_lines, 1,
                               block_height, block_depth, stride);
        };
        workers->Run(Common::DivCeil(block_rows, rows_per_part), unswizzle_part);
        return;
    }
    SwizzleImpl<false>(output, input, pitch, height, depth, block_height, block_depth, stride);
}

void SwizzleTexture(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
                    uint32_t height, uint32_t depth, uint32_t block_height, uint32_t block_depth,
                    uint32_t stride_alignment) {
    const uint32_t stride = Common::AlignUpLog2(width, stride_alignment) * bytes_per_pixel;
    const uint32_t pitch = width * bytes_per_pixel;
    SwizzleImpl<true>(output, input, pitch, height, depth, block_height, block_depth, stride);
}

template <bool TO_LINEAR>
void DispatchSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                     uint32_t width, uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y,
                     uint32_t extent_x, uint32_t extent_y, uint32_t block_height, uint32_t block_depth,
                     uint32_t pitch_linear, uint32_t origin_z) {
    if (origin_y >= height || origin_z >= depth || extent_x == 0 || extent_y == 0) {
        return;
    }
    const uint32_t stride = Common::AlignUpLog2(width * bytes_per_pixel, GOB_SIZE_X_SHIFT);
    const uint32_t row_pixels = stride / bytes_per_pixel;
    if (origin_x >= row_pixels) {
        return;
    }
    extent_x = std::min(extent_x, row_pixels - origin_x);
    const uint32_t origin_bytes = origin_x * bytes_per_pixel;
    const uint32_t extent_bytes = extent_x * bytes_per_pixel;
    const uint32_t new_bpp_shift =
        std::min(4U, static_cast<uint32_t>(std::countr_zero(origin_bytes | extent_bytes | stride)));
    const uint32_t promoted_bpp = 1U << new_bpp_shift;
    if (promoted_bpp > bytes_per_pixel) {
        width = stride >> new_bpp_shift;
        origin_x = origin_bytes >> new_bpp_shift;
        extent_x = extent_bytes >> new_bpp_shift;
        bytes_per_pixel = promoted_bpp;
    }
    switch (bytes_per_pixel) {
#define BPP_CASE(x)                                                                                \
    case x:                                                                                        \
        return SwizzleSubrectImpl<TO_LINEAR, x>(output, input, width, height, depth, origin_x,     \
                                                origin_y, extent_x, extent_y, block_height,        \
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

void SwizzleSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel, uint32_t width,
                    uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x, uint32_t extent_y,
                    uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear, uint32_t origin_z) {
    DispatchSubrect<true>(output, input, bytes_per_pixel, width, height, depth, origin_x, origin_y,
                          extent_x, extent_y, block_height, block_depth, pitch_linear, origin_z);
}

void UnswizzleSubrect(std::span<uint8_t> output, std::span<const uint8_t> input, uint32_t bytes_per_pixel,
                      uint32_t width, uint32_t height, uint32_t depth, uint32_t origin_x, uint32_t origin_y, uint32_t extent_x,
                      uint32_t extent_y, uint32_t block_height, uint32_t block_depth, uint32_t pitch_linear,
                      uint32_t origin_z) {
    DispatchSubrect<false>(output, input, bytes_per_pixel, width, height, depth, origin_x, origin_y,
                           extent_x, extent_y, block_height, block_depth, pitch_linear, origin_z);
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
