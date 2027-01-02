// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <cstring>

#include "yuzu_video_core/texture_cache/expand_format.h"

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include "yuzu_video_core/simd_x64.h"
#endif

namespace VideoCommon {

namespace {

using VideoCore::Surface::PixelFormat;

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_EXP_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_EXP_TARGET(isa) __attribute__((target(isa), noinline))
#endif

uint64_t ExpandG4R4Sse2(const uint8_t* src, uint8_t* dst, uint64_t texels) noexcept {
    uint64_t i = 0;
    const __m128i mask0f = _mm_set1_epi8(0x0F);
    const __m128i maskf0 = _mm_set1_epi8(static_cast<char>(0xF0));
    for (; i + 16 <= texels; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m128i lo_n = _mm_and_si128(v, mask0f);
        const __m128i lo = _mm_or_si128(lo_n, _mm_slli_epi16(lo_n, 4));
        const __m128i hi_n = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
        const __m128i hi = _mm_or_si128(hi_n, _mm_and_si128(v, maskf0));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2), _mm_unpacklo_epi8(lo, hi));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2 + 16), _mm_unpackhi_epi8(lo, hi));
    }
    return i;
}

NXEMU_EXP_TARGET("avx2")
uint64_t ExpandG4R4Avx2(const uint8_t* src, uint8_t* dst, uint64_t texels) noexcept {
    uint64_t i = 0;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i maskf0 = _mm256_set1_epi8(static_cast<char>(0xF0));
    for (; i + 32 <= texels; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        const __m256i lo_n = _mm256_and_si256(v, mask0f);
        const __m256i lo = _mm256_or_si256(lo_n, _mm256_slli_epi16(lo_n, 4));
        const __m256i hi_n = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask0f);
        const __m256i hi = _mm256_or_si256(hi_n, _mm256_and_si256(v, maskf0));
        const __m256i u0 = _mm256_unpacklo_epi8(lo, hi);
        const __m256i u1 = _mm256_unpackhi_epi8(lo, hi);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 2),
                            _mm256_permute2x128_si256(u0, u1, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 2 + 32),
                            _mm256_permute2x128_si256(u0, u1, 0x31));
    }
    _mm256_zeroupper();
    return i;
}

NXEMU_EXP_TARGET("sse4.1")
uint64_t ExpandR32G32B32Sse41(const uint8_t* src, uint8_t* dst, uint64_t texels) noexcept {
    uint64_t i = 0;
    const __m128i one = _mm_set1_epi32(0x3F800000);
    // Process 4 texels = 48 input bytes exact (3x16B loads, zero over-read) -> 64 output bytes.
    for (; i + 4 <= texels; i += 4) {
        const uint8_t* s = src + i * 12;
        uint8_t* d = dst + i * 16;
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 16));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 32));
        const __m128i t0 = _mm_blend_epi16(v0, one, 0xC0);
        const __m128i t1 = _mm_blend_epi16(_mm_alignr_epi8(v1, v0, 12), one, 0xC0);
        const __m128i t2 = _mm_blend_epi16(_mm_alignr_epi8(v2, v1, 8), one, 0xC0);
        const __m128i t3 = _mm_blend_epi16(_mm_srli_si128(v2, 4), one, 0xC0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d), t0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16), t1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 32), t2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 48), t3);
    }
    return i;
}

uint64_t ExpandR32G32B32Sse2(const uint8_t* src, uint8_t* dst, uint64_t texels) noexcept {
    uint64_t i = 0;
    const __m128 one = _mm_set1_ps(1.0f);
    // Stop 1 texel early so each 16-byte load reads within bounds (at least 24 bytes remain).
    for (; i + 2 <= texels; ++i) {
        const __m128 v = _mm_loadu_ps(reinterpret_cast<const float*>(src + i * 12));
        const __m128 hi = _mm_shuffle_ps(v, one, _MM_SHUFFLE(0, 0, 2, 2));
        const __m128 out = _mm_shuffle_ps(v, hi, _MM_SHUFFLE(2, 0, 1, 0));
        _mm_storeu_ps(reinterpret_cast<float*>(dst + i * 16), out);
    }
    return i;
}
#undef NXEMU_EXP_TARGET
#endif

[[nodiscard]] uint64_t TexelCount(const BufferImageCopy& copy) {
    return static_cast<uint64_t>(copy.image_extent.width) * copy.image_extent.height *
           copy.image_extent.depth * copy.image_subresource.num_layers;
}

[[nodiscard]] constexpr uint8_t Widen4To8(uint8_t nibble) {
    return static_cast<uint8_t>((nibble << 4) | nibble);
}

/// G4R4_UNORM -> R8G8_UNORM.
void ExpandG4R4(std::span<const uint8_t> input, std::span<uint8_t> output, uint64_t texels) {
    uint64_t i = 0;
    const uint8_t* const src = input.data();
    uint8_t* const dst = output.data();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    const uint8x16_t mask0f = vdupq_n_u8(0x0F);
    const uint8x16_t maskf0 = vdupq_n_u8(0xF0);
    for (; i + 16 <= texels; i += 16) {
        const uint8x16_t v = vld1q_u8(src + i);
        const uint8x16_t lo_n = vandq_u8(v, mask0f);
        const uint8x16_t lo = vorrq_u8(lo_n, vshlq_n_u8(lo_n, 4));
        const uint8x16_t hi = vorrq_u8(vshrq_n_u8(v, 4), vandq_u8(v, maskf0));
        uint8x16x2_t paired{{lo, hi}};
        vst2q_u8(dst + i * 2, paired);
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    using ExpandFunction = uint64_t (*)(const uint8_t*, uint8_t*, uint64_t) noexcept;
    static const ExpandFunction expand_g4r4 =
        Common::X64Simd::DetectFeatures().avx2 ? ExpandG4R4Avx2 : ExpandG4R4Sse2;
    i = expand_g4r4(src, dst, texels);
    if (i + 16 <= texels) {
        i += ExpandG4R4Sse2(src + i, dst + i * 2, texels - i);
    }
#endif
    for (; i < texels; ++i) {
        const uint8_t packed = src[i];
        dst[i * 2 + 0] = Widen4To8(static_cast<uint8_t>(packed & 0xF));
        dst[i * 2 + 1] = Widen4To8(static_cast<uint8_t>(packed >> 4));
    }
}

/// R32G32B32_FLOAT -> R32G32B32A32_FLOAT.
void ExpandR32G32B32(std::span<const uint8_t> input, std::span<uint8_t> output, uint64_t texels) {
    static constexpr float ONE = 1.0f;
    uint64_t i = 0;
    const uint8_t* const src = input.data();
    uint8_t* const dst = output.data();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    const uint32x4_t vone = vdupq_n_u32(0x3F800000U);
    for (; i + 4 <= texels; i += 4) {
        const uint32x4x3_t rgb = vld3q_u32(reinterpret_cast<const uint32_t*>(src + i * 12));
        uint32x4x4_t rgba{{rgb.val[0], rgb.val[1], rgb.val[2], vone}};
        vst4q_u32(reinterpret_cast<uint32_t*>(dst + i * 16), rgba);
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    using ExpandFunction = uint64_t (*)(const uint8_t*, uint8_t*, uint64_t) noexcept;
    static const ExpandFunction expand_rgb32 =
        Common::X64Simd::DetectFeatures().sse41 ? ExpandR32G32B32Sse41 : ExpandR32G32B32Sse2;
    i = expand_rgb32(src, dst, texels);
#endif
    for (; i < texels; ++i) {
        std::memcpy(dst + i * 16, src + i * 12, 12);
        std::memcpy(dst + i * 16 + 12, &ONE, sizeof(ONE));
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
