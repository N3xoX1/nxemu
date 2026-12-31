// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-FileCopyrightText: fabian "ryg" giesen
// SPDX-License-Identifier: GPL-2.0-or-later AND MIT

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include <stb_dxt.h>
#include <string.h>

#ifdef ARCHITECTURE_x86_64
#include <smmintrin.h>
#include "common/x64/cpu_detect.h"
#endif
#include "common/alignment.h"
#include "yuzu_video_core/textures/bcn.h"
#include "yuzu_video_core/textures/workers.h"

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include <emmintrin.h>
#endif

namespace Tegra::Texture::BCN {

namespace {
inline bool GatherInteriorBlockThresholdAlpha(const uint8_t* src, size_t row_stride,
                                              uint8_t* dst) noexcept {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    const uint32x4_t alpha255 = vdupq_n_u32(0xFF000000U);
    uint32x4_t all_opaque = vdupq_n_u32(0xFFFFFFFFU);
    for (uint32_t j = 0; j < 4; ++j) {
        const uint32x4_t px = vld1q_u32(reinterpret_cast<const uint32_t*>(src + j * row_stride));
        const uint32x4_t mask = vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(px), 31));
        all_opaque = vandq_u32(all_opaque, mask);
        vst1q_u32(reinterpret_cast<uint32_t*>(dst + j * 16),
                  vandq_u32(vorrq_u32(px, alpha255), mask));
    }
    return vminvq_u32(all_opaque) == 0;
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    const __m128i alpha255 = _mm_set1_epi32(static_cast<int>(0xFF000000U));
    __m128i all_opaque = _mm_set1_epi32(-1);
    for (uint32_t j = 0; j < 4; ++j) {
        const __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + j * row_stride));
        const __m128i mask = _mm_srai_epi32(px, 31);
        all_opaque = _mm_and_si128(all_opaque, mask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + j * 16),
                         _mm_and_si128(_mm_or_si128(px, alpha255), mask));
    }
    return _mm_movemask_ps(_mm_castsi128_ps(all_opaque)) != 0xF;
#else
    bool any_alpha = false;
    for (uint32_t j = 0; j < 4; ++j) {
        const uint8_t* row_src = src + j * row_stride;
        uint8_t* row_dst = dst + j * 16;
        for (uint32_t i = 0; i < 4; ++i) {
            if (row_src[i * 4 + 3] >= 128) {
                row_dst[i * 4 + 0] = row_src[i * 4 + 0];
                row_dst[i * 4 + 1] = row_src[i * 4 + 1];
                row_dst[i * 4 + 2] = row_src[i * 4 + 2];
                row_dst[i * 4 + 3] = 255;
            } else {
                any_alpha = true;
                memset(row_dst + i * 4, 0, 4);
            }
        }
    }
    return any_alpha;
#endif
}
} // namespace
#ifdef ARCHITECTURE_x86_64
namespace FastBC {

// Built when the module loads, so outside of the SSE4.1 region: the CPU is not checked yet.
// Best endpoint pair for a single colour, read back from the encoder's own solid blocks.
struct SolidColors {
    std::array<std::array<uint16_t, 2>, 256> five;
    std::array<std::array<uint16_t, 2>, 256> six;
};
static const SolidColors SOLID = [] {
    SolidColors table{};
    for (uint32_t v = 0; v < 256; ++v) {
        std::array<uint8_t, 64> pixels;
        pixels.fill(static_cast<uint8_t>(v));
        for (uint32_t i = 3; i < 64; i += 4) {
            pixels[i] = 255;
        }
        std::array<uint8_t, 8> block;
        stb_compress_bc1_block(block.data(), pixels.data(), 0, STB_DXT_NORMAL);
        uint16_t ends[2];
        std::memcpy(ends, block.data(), sizeof(ends));
        if (block[4] == 0xFF) { // The encoder swapped them: index 3 instead of 2
            std::swap(ends[0], ends[1]);
        }
        for (uint32_t i = 0; i < 2; ++i) {
            table.five[v][i] = static_cast<uint16_t>(ends[i] & 0x1F);
            table.six[v][i] = static_cast<uint16_t>((ends[i] >> 5) & 0x3F);
        }
    }
    return table;
}();

} // namespace FastBC

#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("sse4.1"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("sse4.1")
#endif
// SSE4.1 form of stb_dxt v1.12 (fabian "ryg" giesen, MIT) at STB_DXT_NORMAL quality, for full
// blocks without BC1 transparency. The same integer and float steps in the same order, so it
// gives the same bytes as stb_compress_bc1_block and stb_compress_bc3_block. Where the compiler
// contracts float operations to FMA, rounding and so some bytes can differ.
namespace FastBC {

static constexpr float MIDPOINTS5[32] = {
    0.015686f, 0.047059f, 0.078431f, 0.111765f, 0.145098f, 0.176471f, 0.207843f, 0.241176f,
    0.274510f, 0.305882f, 0.337255f, 0.370588f, 0.403922f, 0.435294f, 0.466667f, 0.5f,
    0.533333f, 0.564706f, 0.596078f, 0.629412f, 0.662745f, 0.694118f, 0.725490f, 0.758824f,
    0.792157f, 0.823529f, 0.854902f, 0.888235f, 0.921569f, 0.952941f, 0.984314f, 1.0f};
static constexpr float MIDPOINTS6[64] = {
    0.007843f, 0.023529f, 0.039216f, 0.054902f, 0.070588f, 0.086275f, 0.101961f, 0.117647f,
    0.133333f, 0.149020f, 0.164706f, 0.180392f, 0.196078f, 0.211765f, 0.227451f, 0.245098f,
    0.262745f, 0.278431f, 0.294118f, 0.309804f, 0.325490f, 0.341176f, 0.356863f, 0.372549f,
    0.388235f, 0.403922f, 0.419608f, 0.435294f, 0.450980f, 0.466667f, 0.482353f, 0.500000f,
    0.517647f, 0.533333f, 0.549020f, 0.564706f, 0.580392f, 0.596078f, 0.611765f, 0.627451f,
    0.643137f, 0.658824f, 0.674510f, 0.690196f, 0.705882f, 0.721569f, 0.737255f, 0.754902f,
    0.772549f, 0.788235f, 0.803922f, 0.819608f, 0.835294f, 0.850980f, 0.866667f, 0.882353f,
    0.898039f, 0.913725f, 0.929412f, 0.945098f, 0.960784f, 0.976471f, 0.992157f, 1.0f};

static uint32_t Solid(uint32_t r, uint32_t g, uint32_t b, uint32_t end) {
    return (uint32_t{SOLID.five[r][end]} << 11) | (uint32_t{SOLID.six[g][end]} << 5) | SOLID.five[b][end];
}

static int32_t HorizontalMin(__m128i v) {
    v = _mm_min_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
    v = _mm_min_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));
    return _mm_cvtsi128_si32(v);
}

struct Block {
    __m128i rows[4];   // R G B A bytes
    __m128i wide[8];   // The same as 16-bit values, two pixels each
    __m128i planes[3]; // R, G and B bytes
    int32_t sums[3];

    // r * x + g * y + b * z for each row of pixels
    void Dots(int32_t x, int32_t y, int32_t z, __m128i (&out)[4]) const {
        const __m128i axis = _mm_set1_epi64x(static_cast<int64_t>(uint64_t{static_cast<uint16_t>(x)} |
                                                              (uint64_t{static_cast<uint16_t>(y)} << 16) |
                                                              (uint64_t{static_cast<uint16_t>(z)} << 32)));
        for (uint32_t i = 0; i < 4; ++i) {
            out[i] = _mm_hadd_epi32(_mm_madd_epi16(wide[i * 2], axis),
                                    _mm_madd_epi16(wide[i * 2 + 1], axis));
        }
    }
};

// 16 palette indices as bytes. The endpoints must differ.
static __m128i Match(const Block& block, uint32_t max16, uint32_t min16) {
    int32_t color[4][3];
    const auto expand = [](uint32_t v, int32_t(&out)[3]) {
        out[0] = static_cast<int32_t>(((v >> 11) * 33) >> 2);
        out[1] = static_cast<int32_t>((((v >> 5) & 0x3F) * 65) >> 4);
        out[2] = static_cast<int32_t>(((v & 0x1F) * 33) >> 2);
    };
    expand(max16, color[0]);
    expand(min16, color[1]);
    int32_t dir[3];
    int32_t stops[4]{};
    for (uint32_t c = 0; c < 3; ++c) {
        color[2][c] = (2 * color[0][c] + color[1][c]) / 3;
        color[3][c] = (2 * color[1][c] + color[0][c]) / 3;
        dir[c] = color[0][c] - color[1][c];
        for (uint32_t i = 0; i < 4; ++i) {
            stops[i] += color[i][c] * dir[c];
        }
    }
    const __m128i c0_point = _mm_set1_epi32(stops[1] + stops[3]);
    const __m128i half_point = _mm_set1_epi32(stops[3] + stops[2]);
    const __m128i c3_point = _mm_set1_epi32(stops[2] + stops[0]);
    __m128i dots[4];
    block.Dots(dir[0], dir[1], dir[2], dots);
    __m128i index[4];
    for (uint32_t i = 0; i < 4; ++i) {
        const __m128i dot = _mm_slli_epi32(dots[i], 1);
        const __m128i low_half = _mm_cmplt_epi32(dot, half_point);
        // Lower half: 1 or 3. Upper half: 2 or 0.
        const __m128i high_bit =
            _mm_blendv_epi8(_mm_cmplt_epi32(dot, c3_point),
                            _mm_andnot_si128(_mm_cmplt_epi32(dot, c0_point), low_half), low_half);
        index[i] = _mm_or_si128(_mm_srli_epi32(low_half, 31),
                                _mm_slli_epi32(_mm_srli_epi32(high_bit, 31), 1));
    }
    return _mm_packus_epi16(_mm_packs_epi32(index[0], index[1]),
                            _mm_packs_epi32(index[2], index[3]));
}

static uint32_t PackIndices(__m128i index) {
    index = _mm_maddubs_epi16(index, _mm_set1_epi16(0x0401));
    index = _mm_madd_epi16(index, _mm_set1_epi32(0x00100001));
    index = _mm_packs_epi32(index, index);
    return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(index, index)));
}

// First colours: the pixels furthest apart along the principal axis.
static void Endpoints(const Block& block, __m128i low, __m128i high, uint32_t& max16, uint32_t& min16) {
    __m128i lo[3];
    __m128i hi[3];
    const __m128i zero = _mm_setzero_si128();
    for (uint32_t c = 0; c < 3; ++c) {
        const __m128i mean = _mm_set1_epi16(static_cast<int16_t>((block.sums[c] + 8) >> 4));
        lo[c] = _mm_sub_epi16(_mm_unpacklo_epi8(block.planes[c], zero), mean);
        hi[c] = _mm_sub_epi16(_mm_unpackhi_epi8(block.planes[c], zero), mean);
    }
    const auto product = [&](uint32_t a, uint32_t b) {
        return _mm_add_epi32(_mm_madd_epi16(lo[a], lo[b]), _mm_madd_epi16(hi[a], hi[b]));
    };
    const __m128i rg = product(0, 1);
    const __m128i rb = product(0, 2);
    const __m128i gb = product(1, 2);
    const __m128 scale = _mm_set1_ps(255.0f);
    // Columns of the symmetric covariance matrix. The last lane is not used.
    const auto column = [&](__m128i a, __m128i b, __m128i c) {
        return _mm_div_ps(
            _mm_cvtepi32_ps(_mm_hadd_epi32(_mm_hadd_epi32(a, b), _mm_hadd_epi32(c, c))), scale);
    };
    const __m128 cov_r = column(product(0, 0), rg, rb);
    const __m128 cov_g = column(rg, product(1, 1), gb);
    const __m128 cov_b = column(rb, gb, product(2, 2));
    __m128 axis = _mm_cvtepi32_ps(_mm_sub_epi32(_mm_cvtepu8_epi32(high), _mm_cvtepu8_epi32(low)));
    for (uint32_t i = 0; i < 4; ++i) {
        const __m128 r = _mm_mul_ps(_mm_shuffle_ps(axis, axis, _MM_SHUFFLE(0, 0, 0, 0)), cov_r);
        const __m128 g = _mm_mul_ps(_mm_shuffle_ps(axis, axis, _MM_SHUFFLE(1, 1, 1, 1)), cov_g);
        const __m128 b = _mm_mul_ps(_mm_shuffle_ps(axis, axis, _MM_SHUFFLE(2, 2, 2, 2)), cov_b);
        axis = _mm_add_ps(_mm_add_ps(r, g), b);
    }
    alignas(16) float v[4];
    _mm_store_ps(v, axis);
    double magnitude = std::fabs(v[0]);
    magnitude = (std::max)(magnitude, static_cast<double>(std::fabs(v[1])));
    magnitude = (std::max)(magnitude, static_cast<double>(std::fabs(v[2])));
    int32_t x = 299; // Nearly flat: use luminance
    int32_t y = 587;
    int32_t z = 114;
    if (!(magnitude < 4.0)) {
        magnitude = 512.0 / magnitude;
        x = static_cast<int32_t>(v[0] * magnitude);
        y = static_cast<int32_t>(v[1] * magnitude);
        z = static_cast<int32_t>(v[2] * magnitude);
    }
    __m128i dots[4];
    block.Dots(x, y, z, dots);
    // The first pixel wins a tie.
    const auto find = [&](__m128i value) {
        const __m128i a =
            _mm_packs_epi32(_mm_cmpeq_epi32(dots[0], value), _mm_cmpeq_epi32(dots[1], value));
        const __m128i b =
            _mm_packs_epi32(_mm_cmpeq_epi32(dots[2], value), _mm_cmpeq_epi32(dots[3], value));
        return static_cast<uint32_t>(
            std::countr_zero(static_cast<uint32_t>(_mm_movemask_epi8(_mm_packs_epi16(a, b)))));
    };
    const int32_t smallest = HorizontalMin(
        _mm_min_epi32(_mm_min_epi32(dots[0], dots[1]), _mm_min_epi32(dots[2], dots[3])));
    const __m128i top =
        _mm_max_epi32(_mm_max_epi32(dots[0], dots[1]), _mm_max_epi32(dots[2], dots[3]));
    const int32_t largest = -HorizontalMin(_mm_sub_epi32(zero, top));
    const auto pack = [&](uint32_t i) {
        alignas(16) uint32_t row[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(row), block.rows[i / 4]);
        const uint32_t pixel = row[i % 4];
        const auto scaled = [](uint32_t a, uint32_t b) {
            const uint32_t t = a * b + 128;
            return (t + (t >> 8)) >> 8;
        };
        return (scaled(pixel & 0xFF, 31) << 11) + (scaled((pixel >> 8) & 0xFF, 63) << 5) +
               scaled((pixel >> 16) & 0xFF, 31);
    };
    max16 = pack(find(_mm_set1_epi32(largest)));
    min16 = pack(find(_mm_set1_epi32(smallest)));
    if (min16 < max16) {
        std::swap(min16, max16);
    }
}

// Least squares fit of both colours to the chosen indices. Returns whether they changed.
static bool Refine(const Block& block, __m128i index, uint32_t& max16, uint32_t& min16) {
    const uint32_t old_max = max16;
    const uint32_t old_min = min16;
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(index, _mm_shuffle_epi8(index, _mm_setzero_si128()))) ==
        0xFFFF) {
        uint32_t mean[3];
        for (uint32_t c = 0; c < 3; ++c) {
            mean[c] = static_cast<uint32_t>(block.sums[c] + 8) >> 4;
        }
        max16 = Solid(mean[0], mean[1], mean[2], 0);
        min16 = Solid(mean[0], mean[1], mean[2], 1);
    } else {
        const __m128i ones = _mm_set1_epi16(1);
        // Thirds of the first colour: 3, 0, 2, 1
        const __m128i weight =
            _mm_shuffle_epi8(_mm_setr_epi8(3, 0, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), index);
        const auto weighted = [&](__m128i v) {
            return _mm_madd_epi16(_mm_maddubs_epi16(v, weight), ones);
        };
        alignas(16) int32_t sums[4];
        _mm_store_si128(
            reinterpret_cast<__m128i*>(sums),
            _mm_hadd_epi32(_mm_hadd_epi32(weighted(block.planes[0]), weighted(block.planes[1])),
                           _mm_hadd_epi32(weighted(block.planes[2]), weighted(weight))));
        const __m128i total = _mm_sad_epu8(weight, _mm_setzero_si128());
        const int32_t w = _mm_cvtsi128_si32(total) + _mm_extract_epi16(total, 4);
        const int32_t xx = sums[3];
        const int32_t xy = 3 * w - xx;
        const int32_t yy = 144 - 6 * w + xx;
        const float f = 3.0f / 255.0f / static_cast<float>(xx * yy - xy * xy);
        const auto quantize = [](float x, int32_t steps, const float* midpoints) {
            x = x < 0 ? 0 : x > 1 ? 1 : x;
            const uint32_t q = static_cast<uint32_t>(static_cast<int32_t>(x * static_cast<float>(steps)));
            return q + (x > midpoints[q] ? 1U : 0U);
        };
        max16 = 0;
        min16 = 0;
        for (uint32_t c = 0; c < 3; ++c) {
            const int32_t at1 = sums[c];
            const int32_t at2 = 3 * block.sums[c] - at1;
            const float a = static_cast<float>(at1 * yy - at2 * xy) * f;
            const float b = static_cast<float>(at2 * xx - at1 * xy) * f;
            if (c == 1) {
                max16 |= quantize(a, 63, MIDPOINTS6) << 5;
                min16 |= quantize(b, 63, MIDPOINTS6) << 5;
            } else {
                max16 |= quantize(a, 31, MIDPOINTS5) << (c == 0 ? 11 : 0);
                min16 |= quantize(b, 31, MIDPOINTS5) << (c == 0 ? 11 : 0);
            }
        }
    }
    const bool changed = old_min != min16 || old_max != max16;
    if (min16 < max16) {
        std::swap(min16, max16);
    }
    return changed;
}

static void CompressColor(uint8_t* dest, const __m128i (&rows)[4], __m128i low, __m128i high) {
    uint32_t max16;
    uint32_t min16;
    uint32_t mask;
    if ((_mm_movemask_epi8(_mm_cmpeq_epi8(low, high)) & 7) == 7) {
        const uint32_t color = static_cast<uint32_t>(_mm_cvtsi128_si32(low));
        max16 = Solid(color & 0xFF, (color >> 8) & 0xFF, (color >> 16) & 0xFF, 0);
        min16 = Solid(color & 0xFF, (color >> 8) & 0xFF, (color >> 16) & 0xFF, 1);
        mask = 0xAAAAAAAA;
    } else {
        Block block;
        const __m128i zero = _mm_setzero_si128();
        const __m128i split = _mm_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15);
        __m128i planar[4];
        for (uint32_t i = 0; i < 4; ++i) {
            block.rows[i] = rows[i];
            block.wide[i * 2] = _mm_unpacklo_epi8(rows[i], zero);
            block.wide[i * 2 + 1] = _mm_unpackhi_epi8(rows[i], zero);
            planar[i] = _mm_shuffle_epi8(rows[i], split);
        }
        const __m128i rg0 = _mm_unpacklo_epi32(planar[0], planar[1]);
        const __m128i rg1 = _mm_unpacklo_epi32(planar[2], planar[3]);
        block.planes[0] = _mm_unpacklo_epi64(rg0, rg1);
        block.planes[1] = _mm_unpackhi_epi64(rg0, rg1);
        block.planes[2] = _mm_unpacklo_epi64(_mm_unpackhi_epi32(planar[0], planar[1]),
                                             _mm_unpackhi_epi32(planar[2], planar[3]));
        for (uint32_t c = 0; c < 3; ++c) {
            const __m128i sum = _mm_sad_epu8(block.planes[c], zero);
            block.sums[c] = _mm_cvtsi128_si32(sum) + _mm_extract_epi16(sum, 4);
        }
        Endpoints(block, low, high, max16, min16);
        __m128i index = max16 != min16 ? Match(block, max16, min16) : zero;
        if (Refine(block, index, max16, min16)) {
            index = max16 != min16 ? Match(block, max16, min16) : zero;
        }
        mask = PackIndices(index);
    }
    if (max16 < min16) {
        std::swap(max16, min16);
        mask ^= 0x55555555;
    }
    const uint32_t ends = max16 | (min16 << 16);
    std::memcpy(dest, &ends, sizeof(ends));
    std::memcpy(dest + 4, &mask, sizeof(mask));
}

static void CompressAlpha(uint8_t* dest, const __m128i (&rows)[4], uint32_t smallest, uint32_t largest) {
    const int32_t mn = static_cast<int32_t>(smallest);
    const int32_t mx = static_cast<int32_t>(largest);
    const int32_t dist = mx - mn;
    const int32_t bias = ((dist < 8) ? (dist - 1) : (dist / 2 + 2)) - mn * 7;
    const __m128i lo = _mm_packs_epi32(_mm_srli_epi32(rows[0], 24), _mm_srli_epi32(rows[1], 24));
    const __m128i hi = _mm_packs_epi32(_mm_srli_epi32(rows[2], 24), _mm_srli_epi32(rows[3], 24));
    const auto indices = [&](__m128i alpha) {
        const auto set = [](int32_t v) { return _mm_set1_epi16(static_cast<int16_t>(v)); };
        __m128i a = _mm_add_epi16(_mm_mullo_epi16(alpha, set(7)), set(bias));
        // Linear position 0 to 7 between the smallest and largest value
        const __m128i t4 = _mm_cmpgt_epi16(a, set(dist * 4 - 1));
        a = _mm_sub_epi16(a, _mm_and_si128(t4, set(dist * 4)));
        const __m128i t2 = _mm_cmpgt_epi16(a, set(dist * 2 - 1));
        a = _mm_sub_epi16(a, _mm_and_si128(t2, set(dist * 2)));
        const __m128i t1 = _mm_cmpgt_epi16(a, set(dist - 1));
        const __m128i negative = _mm_add_epi16(
            _mm_add_epi16(_mm_and_si128(t4, set(-4)), _mm_and_si128(t2, set(-2))), t1);
        const __m128i index = _mm_and_si128(negative, set(7));
        return _mm_xor_si128(index, _mm_srli_epi16(_mm_cmplt_epi16(index, set(2)), 15));
    };
    __m128i packed = _mm_packus_epi16(indices(lo), indices(hi));
    packed = _mm_maddubs_epi16(packed, _mm_set1_epi16(0x0801));  // 6 bits per pair
    packed = _mm_madd_epi16(packed, _mm_set1_epi32(0x00400001)); // 12 bits per row
    alignas(16) uint32_t row[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(row), packed);
    const uint64_t bits = uint64_t{largest} | (uint64_t{smallest} << 8) | (uint64_t{row[0]} << 16) |
                     (uint64_t{row[1]} << 28) | (uint64_t{row[2]} << 40) | (uint64_t{row[3]} << 52);
    std::memcpy(dest, &bits, sizeof(bits));
}

// pitch is in bytes. Returns false for a BC1 block with transparent pixels.
template <bool Bc1>
static bool Compress(uint8_t* dest, const uint8_t* src, size_t pitch) {
    __m128i rows[4];
    for (size_t i = 0; i < 4; ++i) {
        rows[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * pitch));
    }
    __m128i low = _mm_min_epu8(_mm_min_epu8(rows[0], rows[1]), _mm_min_epu8(rows[2], rows[3]));
    __m128i high = _mm_max_epu8(_mm_max_epu8(rows[0], rows[1]), _mm_max_epu8(rows[2], rows[3]));
    low = _mm_min_epu8(low, _mm_shuffle_epi32(low, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm_min_epu8(low, _mm_shuffle_epi32(low, _MM_SHUFFLE(2, 3, 0, 1)));
    high = _mm_max_epu8(high, _mm_shuffle_epi32(high, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm_max_epu8(high, _mm_shuffle_epi32(high, _MM_SHUFFLE(2, 3, 0, 1)));
    const uint32_t smallest = static_cast<uint32_t>(_mm_cvtsi128_si32(low)) >> 24;
    if constexpr (Bc1) {
        if (smallest < 128) {
            return false;
        }
        CompressColor(dest, rows, low, high);
    } else {
        CompressAlpha(dest, rows, smallest, static_cast<uint32_t>(_mm_cvtsi128_si32(high)) >> 24);
        CompressColor(dest + 8, rows, low, high);
    }
    return true;
}

} // namespace FastBC
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif
#endif

using BCNCompressor = void(uint8_t* block_output, const uint8_t* block_input, bool any_alpha);

template <uint32_t BytesPerBlock, bool ThresholdAlpha = false, bool Bc7 = false>
void CompressBCN(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output, BCNCompressor f) {
    constexpr uint8_t alpha_threshold = 128;
    constexpr uint32_t bytes_per_px = 4;
    const uint32_t plane_dim = width * height;
    const size_t row_stride = static_cast<size_t>(width) * bytes_per_px;
    const uint32_t bytes_per_row = BytesPerBlock * Common::DivideUp(width, 4U);
    const uint32_t bytes_per_plane = bytes_per_row * Common::DivideUp(height, 4U);

    Common::ThreadWorker& workers{GetThreadWorkers()};

    for (uint32_t z = 0; z < depth; z++) {
        for (uint32_t y = 0; y < height; y += 4) {
            auto compress_row = [z, y, width, height, plane_dim, row_stride, bytes_per_row,
                                 bytes_per_plane, f, data, output]() {
                const bool full_y = height - y >= 4;
                uint8_t* const out_row =
                    output.data() + size_t{z} * bytes_per_plane + size_t{y / 4} * bytes_per_row;
#ifdef ARCHITECTURE_x86_64
                const bool fast_row = Common::GetCPUCaps().sse4_1 && full_y;
#endif
                for (uint32_t x = 0; x < width; x += 4) {
                    uint8_t* const block_output = out_row + size_t{x / 4} * BytesPerBlock;
                    const uint8_t* const block_src =
                        data.data() +
                        (static_cast<size_t>(z) * plane_dim + static_cast<size_t>(y) * width + x) *
                            bytes_per_px;
#ifdef ARCHITECTURE_x86_64
                    if (!Bc7 && fast_row && width - x >= 4 &&
                        FastBC::Compress<ThresholdAlpha>(block_output, block_src, row_stride)) {
                        continue;
                    }
#endif
                    // Gather 4x4 block of RGBA texels
                    alignas(16) uint8_t input_colors[4][4][4];
                    bool any_alpha = false;

                    if (full_y && width - x >= 4) {
                        if constexpr (ThresholdAlpha) {
                            any_alpha = GatherInteriorBlockThresholdAlpha(
                                block_src, row_stride, reinterpret_cast<uint8_t*>(input_colors));
                        } else {
                            for (uint32_t j = 0; j < 4; ++j) {
                                memcpy(input_colors[j], block_src + j * row_stride, 16);
                            }
                        }
                    } else {
                        for (uint32_t j = 0; j < 4; j++) {
                            for (uint32_t i = 0; i < 4; i++) {
                                // Texels outside of the image: its last row and column for BC7, or zeros
                                const uint32_t px = Bc7 ? std::min(x + i, width - 1) : x + i;
                                const uint32_t py = Bc7 ? std::min(y + j, height - 1) : y + j;
                                const size_t coord = (static_cast<size_t>(z) * plane_dim +
                                                      static_cast<size_t>(py) * width + px) *
                                                     bytes_per_px;

                                if (px < width && py < height) {
                                    if constexpr (ThresholdAlpha) {
                                        if (data[coord + 3] >= alpha_threshold) {
                                            input_colors[j][i][0] = data[coord + 0];
                                            input_colors[j][i][1] = data[coord + 1];
                                            input_colors[j][i][2] = data[coord + 2];
                                            input_colors[j][i][3] = 255;
                                        } else {
                                            any_alpha = true;
                                            memset(input_colors[j][i], 0, bytes_per_px);
                                        }
                                    } else {
                                        memcpy(input_colors[j][i], &data[coord], bytes_per_px);
                                    }
                                } else {
                                    memset(input_colors[j][i], 0, bytes_per_px);
                                }
                            }
                        }
                    }

                    f(block_output, reinterpret_cast<uint8_t*>(input_colors), any_alpha);
                }
            };
            workers.QueueWork(std::move(compress_row));
        }
        workers.WaitForRequests();
    }
}

void CompressBC1(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output) {
    CompressBCN<8, true>(data, width, height, depth, output,
                         [](uint8_t* block_output, const uint8_t* block_input, bool any_alpha) {
                             stb_compress_bc1_block(block_output, block_input, any_alpha,
                                                    STB_DXT_NORMAL);
                         });
}

void CompressBC3(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output) {
    CompressBCN<16, false>(data, width, height, depth, output,
                           [](uint8_t* block_output, const uint8_t* block_input, bool any_alpha) {
                               stb_compress_bc3_block(block_output, block_input, STB_DXT_NORMAL);
                           });
}

/// 2 bit indices of the texels on the line between two end points, for the channels from first to
/// last. The highest bit of the first index is not stored: the end points are swapped if it is set.
static uint64_t MakeBC7Indices(const uint8_t* block_input, int32_t* end0, int32_t* end1, uint32_t first, uint32_t last) {
    int32_t length = 0;
    for (uint32_t c = first; c <= last; ++c) {
        length += (end1[c] - end0[c]) * (end1[c] - end0[c]);
    }
    uint32_t indices = 0;
    for (uint32_t i = 0; i < 16 && length != 0; ++i) {
        int32_t position = 0;
        for (uint32_t c = first; c <= last; ++c) {
            position += (block_input[i * 4 + c] - end0[c]) * (end1[c] - end0[c]);
        }
        const int32_t entry = std::clamp((position * 3 + length / 2) / length, 0, 3);
        indices |= static_cast<uint32_t>(entry) << (2 * i);
    }
    if ((indices & 2) != 0) {
        indices = ~indices;
        std::swap_ranges(end0 + first, end0 + last + 1, end1 + first);
    }
    return (indices >> 1) | (indices & 1);
}

/// Mode 5 of BC7: the alpha has end points and indices of its own, so that 0 and 255 are exact
static void CompressBC7Mode5(uint8_t* block_output, const uint8_t* block_input, const uint8_t* texel0,
                             const uint8_t* texel1) {
    int32_t end0[4]{0, 0, 0, 255};
    int32_t end1[4]{0, 0, 0, 0};
    for (uint32_t c = 0; c < 3; ++c) {
        end0[c] = (texel0[c] & 0xFE) | (texel0[c] >> 7);
        end1[c] = (texel1[c] & 0xFE) | (texel1[c] >> 7);
    }
    for (uint32_t i = 0; i < 16; ++i) {
        end0[3] = std::min(end0[3], static_cast<int32_t>(block_input[i * 4 + 3]));
        end1[3] = std::max(end1[3], static_cast<int32_t>(block_input[i * 4 + 3]));
    }
    const uint64_t color_indices = MakeBC7Indices(block_input, end0, end1, 0, 2);
    const uint64_t alpha_indices = MakeBC7Indices(block_input, end0, end1, 3, 3);
    uint64_t low = 0x20 | (static_cast<uint64_t>(end0[3]) << 50) | (static_cast<uint64_t>(end1[3]) << 58);
    for (uint32_t c = 0; c < 3; ++c) {
        low |= static_cast<uint64_t>(end0[c] >> 1) << (8 + 14 * c);
        low |= static_cast<uint64_t>(end1[c] >> 1) << (15 + 14 * c);
    }
    const uint64_t high =
        (static_cast<uint64_t>(end1[3]) >> 6) | (color_indices << 2) | (alpha_indices << 33);
    memcpy(block_output, &low, sizeof(low));
    memcpy(block_output + sizeof(low), &high, sizeof(high));
}

/// BC7 for textures that the GPU has no memory for, without a search. Mode 6 has 16 entries on one
/// line through the RGBA colours, and its ends are two texels far apart
static void CompressBC7Block(uint8_t* block_output, const uint8_t* block_input) {
    const auto farthest = [block_input](const uint8_t* from, uint32_t channels) {
        const uint8_t* result = from;
        int32_t longest = 0;
        for (uint32_t i = 0; i < 16; ++i) {
            const uint8_t* const texel = block_input + i * 4;
            int32_t distance = 0;
            for (uint32_t c = 0; c < channels; ++c) {
                distance += (texel[c] - from[c]) * (texel[c] - from[c]);
            }
            if (distance > longest) {
                longest = distance;
                result = texel;
            }
        }
        return result;
    };
    const uint8_t* const texel1 = farthest(block_input, 4);
    const uint8_t* const texel0 = farthest(texel1, 4);

    // 7 bits for each channel and one lowest bit for all four, which keeps opaque texels opaque
    int32_t end0[4];
    int32_t end1[4];
    int32_t length = 0;
    for (uint32_t c = 0; c < 4; ++c) {
        end0[c] = (texel0[c] & 0xFE) | (texel0[3] != 0 ? 1 : 0);
        end1[c] = (texel1[c] & 0xFE) | (texel1[3] != 0 ? 1 : 0);
        length += (end1[c] - end0[c]) * (end1[c] - end0[c]);
    }
    bool keeps_alpha = true;
    uint64_t indices = 0;
    for (uint32_t i = 0; i < 16 && length != 0; ++i) {
        int32_t position = 0;
        for (uint32_t c = 0; c < 4; ++c) {
            position += (block_input[i * 4 + c] - end0[c]) * (end1[c] - end0[c]);
        }
        const int32_t entry = std::clamp((position * 15 + length / 2) / length, 0, 15);
        indices |= static_cast<uint64_t>(entry) << (4 * i);
        const int32_t weight = (entry * 64 + 7) / 15;
        const int32_t decoded = ((64 - weight) * end0[3] + weight * end1[3] + 32) >> 6;
        const int32_t alpha = block_input[i * 4 + 3];
        keeps_alpha &= decoded == alpha || (alpha != 0 && alpha != 255);
    }
    if (!keeps_alpha) {
        // Opaque or fully transparent texels would not stay so
        const uint8_t* const color1 = farthest(block_input, 3);
        CompressBC7Mode5(block_output, block_input, farthest(color1, 3), color1);
        return;
    }
    // The first index has no highest bit
    if ((indices & 8) != 0) {
        indices = ~indices;
        std::swap(end0, end1);
    }
    uint64_t low = 0x40 | (static_cast<uint64_t>(end0[0] & 1) << 63);
    for (uint32_t c = 0; c < 4; ++c) {
        low |= static_cast<uint64_t>(end0[c] >> 1) << (7 + 14 * c);
        low |= static_cast<uint64_t>(end1[c] >> 1) << (14 + 14 * c);
    }
    const uint64_t high = (indices & ~0xFULL) | ((indices & 7) << 1) | static_cast<uint64_t>(end1[0] & 1);
    memcpy(block_output, &low, sizeof(low));
    memcpy(block_output + sizeof(low), &high, sizeof(high));
}

void CompressBC7(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output) {
    CompressBCN<16, false, true>(data, width, height, depth, output,
                                 [](uint8_t* block_output, const uint8_t* block_input, bool any_alpha) {
                                     CompressBC7Block(block_output, block_input);
                                 });
}

} // namespace Tegra::Texture::BCN
