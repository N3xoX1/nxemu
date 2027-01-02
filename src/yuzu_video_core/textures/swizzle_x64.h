// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdlib>
#include <string_view>

#include <cstdint>
#include "yuzu_video_core/simd_x64.h"

namespace Tegra::Texture::X64 {

// Keep wider kernels opt-in until they have been timed on native hardware.
// Check OS support for saving the full register state before using AVX-512.
using Common::X64Simd::Kernel;

inline Kernel SelectKernel() {
    const char* value = std::getenv("NXEMU_SWIZZLE_SIMD");
    const std::string_view mode = value ? value : "";
    if (mode == "sse2") {
        return Kernel::Sse2;
    }
    const Kernel supported = Common::X64Simd::DetectKernel();
    if (mode == "avx512") {
        return supported == Kernel::Avx512 ? Kernel::Avx512 : supported;
    }
    if (mode == "avx2") {
        return supported != Kernel::Sse2 ? Kernel::Avx2 : Kernel::Sse2;
    }
    // Default to AVX-512 only on CPUs without 512-bit turbo downclocking (AMD Zen 4/5+);
    // Intel AVX-512 parts default to AVX2 unless explicitly opted in via NXEMU_SWIZZLE_SIMD=avx512.
    return Common::X64Simd::DetectFastKernel();
}

// MSVC supports explicit intrinsics with the baseline /arch setting. Keep
// these routines out of the caller even under link-time optimization.
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_SWIZZLE_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_SWIZZLE_TARGET(isa) __attribute__((target(isa), noinline))
#endif

// Two linear rows A, B map to [A0 B0 A1 B1] and [A2 B2 A3 B3] in
// 16-byte sectors. Processing both 32-byte halves together keeps linear and
// tiled accesses as contiguous 64-byte cache-line bursts.
template <bool TO_TILED>
NXEMU_SWIZZLE_TARGET("avx2")
inline void CopyAvx2(uint8_t* output, const uint8_t* input, size_t tiled, size_t linear,
                     size_t pitch, uint32_t count, uint32_t x_shift) {
    for (uint32_t gob = 0; gob < count; ++gob) {
        for (uint32_t row = 0; row < 8; row += 2) {
            const size_t t0 = tiled + row * 32;
            const size_t t1 = t0 + 256;
            const size_t l0 = linear + row * pitch;
            const size_t l1 = l0 + pitch;
            if constexpr (TO_TILED) {
                const __m256i r0_lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + l0));
                const __m256i r0_hi =
                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + l0 + 32));
                const __m256i r1_lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + l1));
                const __m256i r1_hi =
                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + l1 + 32));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + t0),
                                    _mm256_permute2x128_si256(r0_lo, r1_lo, 0x20));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + t0 + 32),
                                    _mm256_permute2x128_si256(r0_lo, r1_lo, 0x31));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + t1),
                                    _mm256_permute2x128_si256(r0_hi, r1_hi, 0x20));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + t1 + 32),
                                    _mm256_permute2x128_si256(r0_hi, r1_hi, 0x31));
            } else {
                const __m256i a0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + t0));
                const __m256i b0 =
                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + t0 + 32));
                const __m256i a1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + t1));
                const __m256i b1 =
                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + t1 + 32));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + l0),
                                    _mm256_permute2x128_si256(a0, b0, 0x20));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + l0 + 32),
                                    _mm256_permute2x128_si256(a1, b1, 0x20));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + l1),
                                    _mm256_permute2x128_si256(a0, b0, 0x31));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + l1 + 32),
                                    _mm256_permute2x128_si256(a1, b1, 0x31));
            }
        }
        tiled += size_t{1} << x_shift;
        linear += 64;
    }
    _mm256_zeroupper();
}

// AVX-512F can select both halves of each sector from two complete rows.
template <bool TO_TILED>
NXEMU_SWIZZLE_TARGET("avx512f")
inline void CopyAvx512(uint8_t* output, const uint8_t* input, size_t tiled, size_t linear,
                       size_t pitch, uint32_t count, uint32_t x_shift) {
    const __m512i lo = TO_TILED ? _mm512_setr_epi64(0, 1, 8, 9, 2, 3, 10, 11)
                             : _mm512_setr_epi64(0, 1, 4, 5, 8, 9, 12, 13);
    const __m512i hi = TO_TILED ? _mm512_setr_epi64(4, 5, 12, 13, 6, 7, 14, 15)
                             : _mm512_setr_epi64(2, 3, 6, 7, 10, 11, 14, 15);
    for (uint32_t gob = 0; gob < count; ++gob) {
        for (uint32_t row = 0; row < 8; row += 2) {
            const size_t t = tiled + row * 32;
            const size_t l = linear + row * pitch;
            const uint8_t* src = input + (TO_TILED ? l : t);
            uint8_t* dst = output + (TO_TILED ? t : l);
            const __m512i a = _mm512_loadu_si512(src);
            const __m512i b = _mm512_loadu_si512(src + (TO_TILED ? pitch : 256));
            _mm512_storeu_si512(dst, _mm512_permutex2var_epi64(a, lo, b));
            _mm512_storeu_si512(dst + (TO_TILED ? 256 : pitch), _mm512_permutex2var_epi64(a, hi, b));
        }
        tiled += size_t{1} << x_shift;
        linear += 64;
    }
    _mm256_zeroupper();
}

#undef NXEMU_SWIZZLE_TARGET
} // namespace Tegra::Texture::X64
