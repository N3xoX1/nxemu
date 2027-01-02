// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "yuzu_video_core/simd_x64.h"
#endif

namespace VideoCommon {

namespace IndexDetail {
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_IDX_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_IDX_TARGET(isa) __attribute__((target(isa), noinline))
#endif

inline size_t WidenIndicesSse2(const uint8_t* src, size_t n, bool restart, uint8_t marker,
                               uint16_t* out) noexcept {
    size_t i = 0;
    const __m128i zero = _mm_setzero_si128();
    if (!restart) {
        for (; i + 16 <= n; i += 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_unpacklo_epi8(v, zero));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 8), _mm_unpackhi_epi8(v, zero));
        }
    } else {
        const __m128i vmarker = _mm_set1_epi16(static_cast<short>(marker));
        for (; i + 16 <= n; i += 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
            const __m128i lo = _mm_unpacklo_epi8(v, zero);
            const __m128i hi = _mm_unpackhi_epi8(v, zero);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i),
                             _mm_or_si128(lo, _mm_cmpeq_epi16(lo, vmarker)));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 8),
                             _mm_or_si128(hi, _mm_cmpeq_epi16(hi, vmarker)));
        }
    }
    return i;
}

NXEMU_IDX_TARGET("avx2")
inline size_t WidenIndicesAvx2(const uint8_t* src, size_t n, bool restart, uint8_t marker,
                               uint16_t* out) noexcept {
    size_t i = 0;
    if (!restart) {
        for (; i + 32 <= n; i += 32) {
            const __m256i lo = _mm256_cvtepu8_epi16(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
            const __m256i hi = _mm256_cvtepu8_epi16(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), lo);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i + 16), hi);
        }
        if (i + 16 <= n) {
            const __m256i lo = _mm256_cvtepu8_epi16(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), lo);
            i += 16;
        }
    } else {
        const __m256i vmarker = _mm256_set1_epi16(static_cast<short>(marker));
        for (; i + 32 <= n; i += 32) {
            const __m256i lo = _mm256_cvtepu8_epi16(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
            const __m256i hi = _mm256_cvtepu8_epi16(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i),
                                _mm256_or_si256(lo, _mm256_cmpeq_epi16(lo, vmarker)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i + 16),
                                _mm256_or_si256(hi, _mm256_cmpeq_epi16(hi, vmarker)));
        }
        if (i + 16 <= n) {
            const __m256i lo = _mm256_cvtepu8_epi16(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i),
                                _mm256_or_si256(lo, _mm256_cmpeq_epi16(lo, vmarker)));
            i += 16;
        }
    }
    _mm256_zeroupper();
    return i;
}

inline void ExpandTriangleFanU32Sse2(const uint8_t* src, uint32_t triangles, uint32_t base,
                                     uint32_t* out) noexcept {
    uint32_t center_raw;
    std::memcpy(&center_raw, src, sizeof(center_raw));
    const uint32_t center = center_raw + base;
    const __m128i vbase = _mm_set1_epi32(static_cast<int>(base));
    const __m128i vcenter = _mm_set1_epi32(static_cast<int>(center));
    uint32_t t = 0;
    // Process 2 triangles per iteration while 4 elements [v1..v4] are in bounds (t + 3 <= triangles).
    for (; t + 3 <= triangles; t += 2, out += 6) {
        const __m128i v = _mm_add_epi32(
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size_t{t + 1} * 4)), vbase);
        // [c, v1, v2, c]: unpacklo(c, v) = [c, v1, c, v2]; shuffle 0xB4 = [0, 1, 3, 2]
        const __m128i t01 = _mm_unpacklo_epi32(vcenter, v);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_shuffle_epi32(t01, 0xB4));
        // [v2, v3]
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 4), _mm_srli_si128(v, 4));
    }
    for (; t < triangles; ++t) {
        uint32_t a, b;
        std::memcpy(&a, src + size_t{t + 1} * 4, 4);
        std::memcpy(&b, src + size_t{t + 2} * 4, 4);
        *out++ = center;
        *out++ = a + base;
        *out++ = b + base;
    }
}

inline void ExpandTriangleFanU16Sse2(const uint8_t* src, uint32_t triangles, uint32_t base,
                                     uint32_t* out) noexcept {
    uint16_t center_raw;
    std::memcpy(&center_raw, src, sizeof(center_raw));
    const uint32_t center = static_cast<uint32_t>(center_raw) + base;
    const __m128i zero = _mm_setzero_si128();
    const __m128i vbase = _mm_set1_epi32(static_cast<int>(base));
    const __m128i vcenter = _mm_set1_epi32(static_cast<int>(center));
    uint32_t t = 0;
    for (; t + 3 <= triangles; t += 2, out += 6) {
        const __m128i raw =
            _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + size_t{t + 1} * 2));
        const __m128i v = _mm_add_epi32(_mm_unpacklo_epi16(raw, zero), vbase);
        const __m128i t01 = _mm_unpacklo_epi32(vcenter, v);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_shuffle_epi32(t01, 0xB4));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 4), _mm_srli_si128(v, 4));
    }
    for (; t < triangles; ++t) {
        uint16_t a, b;
        std::memcpy(&a, src + size_t{t + 1} * 2, 2);
        std::memcpy(&b, src + size_t{t + 2} * 2, 2);
        *out++ = center;
        *out++ = static_cast<uint32_t>(a) + base;
        *out++ = static_cast<uint32_t>(b) + base;
    }
}

inline uint32_t ExpandLinearSse2(const uint8_t* src, uint32_t index_size, uint32_t count,
                                 uint32_t base, uint32_t* out) noexcept {
    uint32_t i = 0;
    const __m128i zero = _mm_setzero_si128();
    const __m128i vbase = _mm_set1_epi32(static_cast<int>(base));
    if (index_size == 4) {
        for (; count - i >= 4; i += 4) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size_t{i} * 4));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_add_epi32(v, vbase));
        }
    } else if (index_size == 2) {
        for (; count - i >= 8; i += 8) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size_t{i} * 2));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i),
                             _mm_add_epi32(_mm_unpacklo_epi16(v, zero), vbase));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 4),
                             _mm_add_epi32(_mm_unpackhi_epi16(v, zero), vbase));
        }
    } else if (index_size == 1) {
        for (; count - i >= 8; i += 8) {
            const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + i));
            const __m128i w = _mm_unpacklo_epi8(v, zero);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i),
                             _mm_add_epi32(_mm_unpacklo_epi16(w, zero), vbase));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 4),
                             _mm_add_epi32(_mm_unpackhi_epi16(w, zero), vbase));
        }
    }
    return i;
}

NXEMU_IDX_TARGET("avx2")
inline uint32_t ExpandLinearAvx2(const uint8_t* src, uint32_t index_size, uint32_t count,
                                 uint32_t base, uint32_t* out) noexcept {
    uint32_t i = 0;
    const __m256i vbase = _mm256_set1_epi32(static_cast<int>(base));
    if (index_size == 4) {
        for (; count - i >= 8; i += 8) {
            const __m256i v =
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + size_t{i} * 4));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), _mm256_add_epi32(v, vbase));
        }
    } else if (index_size == 2) {
        for (; count - i >= 8; i += 8) {
            const __m256i v = _mm256_cvtepu16_epi32(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size_t{i} * 2)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), _mm256_add_epi32(v, vbase));
        }
    } else if (index_size == 1) {
        for (; count - i >= 8; i += 8) {
            const __m256i v =
                _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + i)));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), _mm256_add_epi32(v, vbase));
        }
    }
    _mm256_zeroupper();
    return i;
}
#undef NXEMU_IDX_TARGET
#endif
} // namespace IndexDetail

/// Topologies some host APIs don't draw: their vertices are listed again as triangles or lines.
enum class IndexExpansion : uint8_t {
    None,
    Quads,
    QuadStrip,
    TriangleFan, ///< Polygons too
    LineLoop,
};

/// Quads of a quad list or strip of num_vertices vertices.
[[nodiscard]] constexpr uint32_t QuadCount(uint32_t num_vertices, bool is_strip) noexcept {
    if (num_vertices < 4) {
        return 0;
    }
    return is_strip ? (num_vertices - 2) / 2 : num_vertices / 4;
}

/// Vertices from the start of a quad to the start of the next one.
[[nodiscard]] constexpr uint32_t QuadStep(bool is_strip) noexcept {
    return is_strip ? 2 : 4;
}

/// Vertices of a quad that its two triangles are made of. Going around a quad of a list takes its
/// vertices in order, and a quad of a strip 0, 1, 3, 2: both triangles go the same way around, so
/// they face as the quad does. Flat values come from the first vertex of a quad or from its last,
/// which starts or ends both triangles. The hardware splits quads from the first vertex to the
/// opposite one: only a list whose last vertex provokes has to be split along the other diagonal.
/// The index conversion shader of Metal has the corners of a first vertex that provokes.
[[nodiscard]] constexpr std::array<uint32_t, 6> QuadCorners(bool is_strip,
                                                            bool provoking_last) noexcept {
    if (is_strip) {
        return provoking_last ? std::array<uint32_t, 6>{0, 1, 3, 2, 0, 3}
                              : std::array<uint32_t, 6>{0, 1, 3, 0, 3, 2};
    }
    return provoking_last ? std::array<uint32_t, 6>{0, 1, 3, 1, 2, 3}
                          : std::array<uint32_t, 6>{0, 1, 2, 0, 2, 3};
}

/// Indices that @p count vertices give. Computed on 64 bits: the count comes from the guest.
[[nodiscard]] constexpr uint64_t ExpandedIndexCount(IndexExpansion expansion,
                                                    uint64_t count) noexcept {
    switch (expansion) {
    case IndexExpansion::Quads:
        return count / 4 * 6;
    case IndexExpansion::QuadStrip:
        return count >= 4 ? (count - 2) / 2 * 6 : 0;
    case IndexExpansion::TriangleFan:
        return count >= 3 ? (count - 2) * 3 : 0;
    case IndexExpansion::LineLoop:
        return count >= 2 ? count + 1 : 0;
    case IndexExpansion::None:
        break;
    }
    return count;
}

/// Writes the ExpandedIndexCount(expansion, count) indices of @p count vertices, vertex(i) being the
/// i-th one.
template <typename Vertex>
void ExpandIndices(IndexExpansion expansion, bool provoking_last, uint32_t count, uint32_t* out,
                   Vertex&& vertex) {
    const uint64_t total = ExpandedIndexCount(expansion, count);
    switch (expansion) {
    case IndexExpansion::Quads:
    case IndexExpansion::QuadStrip: {
        const bool strip = expansion == IndexExpansion::QuadStrip;
        const std::array<uint32_t, 6> corners = QuadCorners(strip, provoking_last);
        const uint32_t stride = QuadStep(strip);
        const uint32_t quads = static_cast<uint32_t>(total / 6);
        for (uint32_t quad = 0; quad < quads; ++quad) {
            const uint32_t base = quad * stride;
            const std::array<uint32_t, 4> values{vertex(base), vertex(base + 1), vertex(base + 2),
                                                 vertex(base + 3)};
            for (const uint32_t corner : corners) {
                *out++ = values[corner];
            }
        }
        break;
    }
    case IndexExpansion::TriangleFan: {
        // Every triangle shares the first vertex
        const uint32_t triangles = static_cast<uint32_t>(total / 3);
        const uint32_t center = triangles != 0 ? vertex(0) : 0;
        for (uint32_t triangle = 0; triangle < triangles; ++triangle) {
            *out++ = center;
            *out++ = vertex(triangle + 1);
            *out++ = vertex(triangle + 2);
        }
        break;
    }
    case IndexExpansion::LineLoop:
        if (total == 0) {
            break;
        }
        [[fallthrough]];
    case IndexExpansion::None:
        for (uint32_t i = 0; i < count; ++i) {
            *out++ = vertex(i);
        }
        if (expansion == IndexExpansion::LineLoop) {
            *out = vertex(0);
        }
        break;
    }
}

namespace IndexDetail {
// Specialize outside the loop. Derive the shuffle from the same corner order as the scalar path.
template <bool Strip, bool Last, typename Index>
inline void ExpandQuads(const uint8_t* source, uint32_t count, uint32_t base, uint32_t* out) {
    constexpr std::array<uint32_t, 6> corners = QuadCorners(Strip, Last);
    const uint32_t quads = QuadCount(count, Strip);
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    constexpr std::array<uint8_t, 24> table = [=] {
        std::array<uint8_t, 24> bytes{};
        for (size_t i = 0; i < bytes.size(); ++i) {
            bytes[i] = static_cast<uint8_t>(4 * corners[i / 4] + i % 4);
        }
        return bytes;
    }();
    const uint8x16_t first = vld1q_u8(table.data());
    const uint8x8_t last = vld1_u8(table.data() + 16);
    const uint32x4_t bias = vdupq_n_u32(base);
    for (uint32_t q = 0; q < quads; ++q, source += QuadStep(Strip) * sizeof(Index), out += 6) {
        Index indices[4];
        std::memcpy(indices, source, sizeof(indices));
        uint32x4_t values;
        if constexpr (sizeof(Index) == 2) {
            values = vmovl_u16(vld1_u16(indices));
        } else {
            values = vld1q_u32(indices);
        }
        const uint8x16_t v = vreinterpretq_u8_u32(vaddq_u32(values, bias));
        vst1q_u32(out, vreinterpretq_u32_u8(vqtbl1q_u8(v, first)));
        vst1_u32(out + 4, vreinterpret_u32_u8(vqtbl1_u8(v, last)));
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i bias = _mm_set1_epi32(static_cast<int>(base));
    constexpr int first = _MM_SHUFFLE(corners[3], corners[2], corners[1], corners[0]);
    constexpr int last = _MM_SHUFFLE(0, 0, corners[5], corners[4]);
    for (uint32_t q = 0; q < quads; ++q, source += QuadStep(Strip) * sizeof(Index), out += 6) {
        const __m128i* src = reinterpret_cast<const __m128i*>(source);
        const __m128i indices = sizeof(Index) == 2
                                 ? _mm_unpacklo_epi16(_mm_loadl_epi64(src), _mm_setzero_si128())
                                 : _mm_loadu_si128(src);
        const __m128i v = _mm_add_epi32(indices, bias);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_shuffle_epi32(v, first));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 4), _mm_shuffle_epi32(v, last));
    }
#endif
}
} // namespace IndexDetail

/// Same from the guest's indices of @p index_size bytes, with @p base added to each.
inline void ExpandGuestIndices(IndexExpansion expansion, bool provoking_last,
                               const uint8_t* source, uint32_t index_size, uint32_t count,
                               uint32_t base, uint32_t* out) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC) || defined(__x86_64__) || defined(_M_X64)
    if ((expansion == IndexExpansion::Quads || expansion == IndexExpansion::QuadStrip) &&
        (index_size == 2 || index_size == 4)) {
        const auto expand = [&]<bool Strip, bool Last>() {
            if (index_size == 2) {
                IndexDetail::ExpandQuads<Strip, Last, uint16_t>(source, count, base, out);
            } else {
                IndexDetail::ExpandQuads<Strip, Last, uint32_t>(source, count, base, out);
            }
        };
        if (expansion == IndexExpansion::QuadStrip) {
            return provoking_last ? expand.template operator()<true, true>()
                                  : expand.template operator()<true, false>();
        }
        return provoking_last ? expand.template operator()<false, true>()
                              : expand.template operator()<false, false>();
    }
#endif
    if (expansion == IndexExpansion::TriangleFan && count >= 3) {
        const uint32_t triangles = count - 2;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
        if (index_size == 4 || index_size == 2) {
            uint32_t center = 0;
            if (index_size == 4) {
                std::memcpy(&center, source, 4);
            } else {
                uint16_t center16 = 0;
                std::memcpy(&center16, source, 2);
                center = center16;
            }
            center += base;
            const uint32x4_t vbase = vdupq_n_u32(base);
            const uint32x4_t vcenter = vdupq_n_u32(center);
            uint32_t t = 0;
            // Process 2 triangles per iteration while 4 elements [v1..v4] are in bounds (t + 3 <= triangles).
            for (; t + 3 <= triangles; t += 2, out += 6) {
                uint32x4_t v;
                if (index_size == 4) {
                    uint32_t tmp[4];
                    std::memcpy(tmp, source + size_t{t + 1} * 4, 16);
                    v = vaddq_u32(vld1q_u32(tmp), vbase);
                } else {
                    uint16_t tmp[4];
                    std::memcpy(tmp, source + size_t{t + 1} * 2, 8);
                    v = vaddq_u32(vmovl_u16(vld1_u16(tmp)), vbase);
                }
                // [c, v1, v2, c] then [v2, v3]
                const uint32x4_t first4 = vsetq_lane_u32(center, vextq_u32(vcenter, v, 3), 3);
                vst1q_u32(out, first4);
                vst1_u32(out + 4, vget_low_u32(vextq_u32(v, v, 1)));
            }
            for (; t < triangles; ++t) {
                uint32_t a = 0;
                uint32_t b = 0;
                if (index_size == 4) {
                    std::memcpy(&a, source + size_t{t + 1} * 4, 4);
                    std::memcpy(&b, source + size_t{t + 2} * 4, 4);
                } else {
                    uint16_t a16 = 0;
                    uint16_t b16 = 0;
                    std::memcpy(&a16, source + size_t{t + 1} * 2, 2);
                    std::memcpy(&b16, source + size_t{t + 2} * 2, 2);
                    a = a16;
                    b = b16;
                }
                *out++ = center;
                *out++ = a + base;
                *out++ = b + base;
            }
            return;
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
        if (index_size == 4) {
            IndexDetail::ExpandTriangleFanU32Sse2(source, triangles, base, out);
            return;
        }
        if (index_size == 2) {
            IndexDetail::ExpandTriangleFanU16Sse2(source, triangles, base, out);
            return;
        }
#endif
    } else if (expansion == IndexExpansion::None ||
               (expansion == IndexExpansion::LineLoop && count >= 2)) {
        uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
        const uint32x4_t vbase = vdupq_n_u32(base);
        if (index_size == 4) {
            for (; count - i >= 4; i += 4) {
                uint32_t tmp[4];
                std::memcpy(tmp, source + size_t{i} * 4, 16);
                vst1q_u32(out + i, vaddq_u32(vld1q_u32(tmp), vbase));
            }
        } else if (index_size == 2) {
            for (; count - i >= 8; i += 8) {
                uint16_t tmp[8];
                std::memcpy(tmp, source + size_t{i} * 2, 16);
                const uint16x8_t v = vld1q_u16(tmp);
                vst1q_u32(out + i, vaddq_u32(vmovl_u16(vget_low_u16(v)), vbase));
                vst1q_u32(out + i + 4, vaddq_u32(vmovl_high_u16(v), vbase));
            }
        } else if (index_size == 1) {
            for (; count - i >= 8; i += 8) {
                const uint16x8_t w = vmovl_u8(vld1_u8(source + i));
                vst1q_u32(out + i, vaddq_u32(vmovl_u16(vget_low_u16(w)), vbase));
                vst1q_u32(out + i + 4, vaddq_u32(vmovl_high_u16(w), vbase));
            }
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
        using ExpandFunction = uint32_t (*)(const uint8_t*, uint32_t, uint32_t, uint32_t,
                                            uint32_t*) noexcept;
        static const ExpandFunction expand_linear = Common::X64Simd::DetectFeatures().avx2
                                                        ? IndexDetail::ExpandLinearAvx2
                                                        : IndexDetail::ExpandLinearSse2;
        i = expand_linear(source, index_size, count, base, out);
#endif
        const auto read_at = [source, index_size, base](uint32_t at) -> uint32_t {
            if (index_size == 1) {
                return static_cast<uint32_t>(source[at]) + base;
            }
            if (index_size == 2) {
                uint16_t v;
                std::memcpy(&v, source + size_t{at} * 2, 2);
                return static_cast<uint32_t>(v) + base;
            }
            uint32_t v;
            std::memcpy(&v, source + size_t{at} * 4, 4);
            return v + base;
        };
        for (; i < count; ++i) {
            out[i] = read_at(i);
        }
        if (expansion == IndexExpansion::LineLoop) {
            out[count] = out[0];
        }
        return;
    }
    const auto expand = [&]<typename T>(T) {
        ExpandIndices(expansion, provoking_last, count, out, [source, base](uint32_t at) {
            T value;
            std::memcpy(&value, source + size_t{at} * sizeof(T), sizeof(T));
            return static_cast<uint32_t>(value) + base;
        });
    };
    switch (index_size) {
    case 1:
        return expand(uint8_t{});
    case 2:
        return expand(uint16_t{});
    default:
        return expand(uint32_t{});
    }
}

/// Widens 8-bit indices. With @p restart, those equal to @p marker become the all-ones value on which
/// the host APIs restart a primitive.
inline void WidenIndices(std::span<const uint8_t> indices, bool restart, uint8_t marker,
                         uint16_t* out) {
    size_t i = 0;
    const size_t n = indices.size();
    const uint8_t* const src = indices.data();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    if (!restart) {
        for (; i + 16 <= n; i += 16) {
            const uint8x16_t v = vld1q_u8(src + i);
            vst1q_u16(out + i, vmovl_u8(vget_low_u8(v)));
            vst1q_u16(out + i + 8, vmovl_high_u8(v));
        }
    } else {
        const uint16x8_t vmarker = vdupq_n_u16(marker);
        for (; i + 16 <= n; i += 16) {
            const uint8x16_t v = vld1q_u8(src + i);
            const uint16x8_t lo = vmovl_u8(vget_low_u8(v));
            const uint16x8_t hi = vmovl_high_u8(v);
            vst1q_u16(out + i, vorrq_u16(lo, vceqq_u16(lo, vmarker)));
            vst1q_u16(out + i + 8, vorrq_u16(hi, vceqq_u16(hi, vmarker)));
        }
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    using WidenFunction = size_t (*)(const uint8_t*, size_t, bool, uint8_t, uint16_t*) noexcept;
    static const WidenFunction widen = Common::X64Simd::DetectFeatures().avx2
                                           ? IndexDetail::WidenIndicesAvx2
                                           : IndexDetail::WidenIndicesSse2;
    i = widen(src, n, restart, marker, out);
#endif
    if (!restart) {
        for (; i < n; ++i) {
            out[i] = src[i];
        }
        return;
    }
    for (; i < n; ++i) {
        out[i] = src[i] == marker ? uint16_t{0xFFFF} : uint16_t{src[i]};
    }
}

} // namespace VideoCommon
