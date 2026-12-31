// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace Tegra::Engines::RegisterChanges {

// One bit per 32-bit register, lowest address first. Only called for full
// groups of 16 words, so unaligned loads never cross the end of a packet.
using Compare = uint32_t (*)(const uint32_t*, const uint32_t*) noexcept;

inline uint32_t Portable(const uint32_t* a, const uint32_t* b) noexcept {
    uint32_t changes = 0;
    for (size_t i = 0; i < 16; ++i) {
        changes |= static_cast<uint32_t>(a[i] != b[i]) << i;
    }
    return changes;
}

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
inline uint32_t Neon(const uint32_t* a, const uint32_t* b) noexcept {
    static constexpr uint16_t kLoBits[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    static constexpr uint16_t kHiBits[8] = {256, 512, 1024, 2048, 4096, 8192, 16384, 32768};
    const auto equal = [&](size_t i) { return vceqq_u32(vld1q_u32(a + i), vld1q_u32(b + i)); };
    const uint16x8_t lo = vcombine_u16(vmovn_u32(equal(0)), vmovn_u32(equal(4)));
    const uint16x8_t hi = vcombine_u16(vmovn_u32(equal(8)), vmovn_u32(equal(12)));
    const uint16x8_t bits = vorrq_u16(vandq_u16(lo, vld1q_u16(kLoBits)),
                                vandq_u16(hi, vld1q_u16(kHiBits)));
    return vaddvq_u16(bits) ^ 0xffffU;
}
#elif defined(__x86_64__) || defined(_M_X64)
inline uint32_t Sse2(const uint32_t* a, const uint32_t* b) noexcept {
    const auto equal = [&](size_t i) {
        return _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i)));
    };
    const __m128i lo = _mm_packs_epi32(equal(0), equal(4));
    const __m128i hi = _mm_packs_epi32(equal(8), equal(12));
    return _mm_movemask_epi8(_mm_packs_epi16(lo, hi)) ^ 0xffffU;
}
#endif

} // namespace Tegra::Engines::RegisterChanges
