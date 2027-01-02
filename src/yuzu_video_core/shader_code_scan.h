// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <bit>
#include <cstddef>
#include <cstdlib>
#include <span>
#include <string_view>

#include <cstdint>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "yuzu_video_core/simd_x64.h"
#endif

namespace VideoCommon::ShaderScan {

using Scan = size_t (*)(std::span<const uint64_t>) noexcept;
// Both terminating self-branches have the same encoding except bit 23.
inline constexpr uint64_t Branch = 0xE2400FFFFF87000FULL;
inline constexpr uint64_t Variant = 1ULL << 23;

inline size_t Finish(std::span<const uint64_t> words, size_t i) noexcept {
    while (i < words.size() && (words[i] | Variant) != Branch) {
        ++i;
    }
    return i;
}

inline size_t Portable(std::span<const uint64_t> words) noexcept {
    size_t i = 0;
    for (; i + 8 <= words.size(); i += 8) {
        uint64_t match = 0;
        for (size_t j = 0; j < 8; ++j) {
            match |= ((words[i + j] | Variant) == Branch);
        }
        if (match) {
            break;
        }
    }
    return Finish(words, i);
}

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
inline size_t Neon(std::span<const uint64_t> words) noexcept {
    const auto matches = [](const uint64_t* p) {
        return vceqq_u64(vorrq_u64(vld1q_u64(p), vdupq_n_u64(Variant)), vdupq_n_u64(Branch));
    };
    size_t i = 0;
    for (; i + 8 <= words.size(); i += 8) {
        const uint64_t* p = words.data() + i;
        const uint64x2_t low = vorrq_u64(matches(p), matches(p + 2));
        const uint64x2_t high = vorrq_u64(matches(p + 4), matches(p + 6));
        if (vmaxvq_u32(vreinterpretq_u32_u64(vorrq_u64(low, high)))) {
            break;
        }
    }
    return Finish(words, i);
}
#elif defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_SCAN_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_SCAN_TARGET(isa) __attribute__((target(isa), noinline))
#endif

NXEMU_SCAN_TARGET("sse4.1")
inline size_t Sse41(std::span<const uint64_t> words) noexcept {
    const __m128i branch = _mm_set1_epi64x(std::bit_cast<int64_t>(Branch));
    const __m128i variant = _mm_set1_epi64x(Variant);
    size_t i = 0;
    for (; i + 8 <= words.size(); i += 8) {
        const uint64_t* p = words.data() + i;
        const __m128i m0 = _mm_cmpeq_epi64(
            _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), variant), branch);
        const __m128i m1 = _mm_cmpeq_epi64(
            _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 2)), variant),
            branch);
        const __m128i m2 = _mm_cmpeq_epi64(
            _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 4)), variant),
            branch);
        const __m128i m3 = _mm_cmpeq_epi64(
            _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 6)), variant),
            branch);
        const unsigned mask =
            static_cast<unsigned>(_mm_movemask_pd(_mm_castsi128_pd(m0))) |
            (static_cast<unsigned>(_mm_movemask_pd(_mm_castsi128_pd(m1))) << 2) |
            (static_cast<unsigned>(_mm_movemask_pd(_mm_castsi128_pd(m2))) << 4) |
            (static_cast<unsigned>(_mm_movemask_pd(_mm_castsi128_pd(m3))) << 6);
        if (mask) {
            return i + std::countr_zero(mask);
        }
    }
    return Finish(words, i);
}

NXEMU_SCAN_TARGET("avx2")
inline size_t Avx2(std::span<const uint64_t> words) noexcept {
    const __m256i branch = _mm256_set1_epi64x(std::bit_cast<int64_t>(Branch));
    const __m256i variant = _mm256_set1_epi64x(Variant);
    size_t i = 0;
    for (; i + 8 <= words.size(); i += 8) {
        const uint64_t* p = words.data() + i;
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 4));
        const __m256i low = _mm256_cmpeq_epi64(_mm256_or_si256(a, variant), branch);
        const __m256i high = _mm256_cmpeq_epi64(_mm256_or_si256(b, variant), branch);
        const unsigned mask = _mm256_movemask_pd(_mm256_castsi256_pd(low)) |
                              (_mm256_movemask_pd(_mm256_castsi256_pd(high)) << 4);
        if (mask) {
            _mm256_zeroupper();
            return i + std::countr_zero(mask);
        }
    }
    _mm256_zeroupper();
    return Finish(words, i);
}

NXEMU_SCAN_TARGET("avx512f")
inline size_t Avx512(std::span<const uint64_t> words) noexcept {
    const __m512i branch = _mm512_set1_epi64(std::bit_cast<int64_t>(Branch));
    const __m512i variant = _mm512_set1_epi64(Variant);
    size_t i = 0;
    for (; i + 8 <= words.size(); i += 8) {
        const __m512i data = _mm512_loadu_si512(words.data() + i);
        const unsigned mask = _mm512_cmpeq_epi64_mask(_mm512_or_si512(data, variant), branch);
        if (mask) {
            _mm256_zeroupper();
            return i + std::countr_zero(mask);
        }
    }
    _mm256_zeroupper();
    return Finish(words, i);
}
#undef NXEMU_SCAN_TARGET
#endif

inline Scan Select() noexcept {
    const char* setting = std::getenv("NXEMU_SHADER_SCAN");
    const std::string_view mode = setting ? setting : "";
    if (mode == "portable") {
        return Portable;
    }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    return Neon;
#elif defined(__x86_64__) || defined(_M_X64)
    const Common::X64Simd::Features features = Common::X64Simd::DetectFeatures();
    if (mode == "avx512" && features.avx512f) {
        return Avx512;
    }
    if (mode == "avx2" && features.avx2) {
        return Avx2;
    }
    if (mode == "sse41" && features.sse41) {
        return Sse41;
    }
    if (features.avx512_no_downclock) {
        return Avx512;
    }
    if (features.avx2) {
        return Avx2;
    }
    return features.sse41 ? Sse41 : Portable;
#else
    return Portable;
#endif
}

} // namespace VideoCommon::ShaderScan

namespace VideoCommon {

inline size_t FindShaderEnd(std::span<const uint64_t> words) noexcept {
    static const ShaderScan::Scan scan = ShaderScan::Select();
    return scan(words);
}

} // namespace VideoCommon
