// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(_M_X64) || defined(__x86_64__)
#include "yuzu_video_core/simd_x64.h"
#endif

namespace Common {

namespace ReadbackDetail {

using Comparer = bool (*)(const unsigned char*, const unsigned char*, std::size_t);

inline bool EqualPortable(const unsigned char* lhs, const unsigned char* rhs, std::size_t size) {
    return size == 0 || std::memcmp(lhs, rhs, size) == 0;
}

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
inline bool EqualNeon(const unsigned char* lhs, const unsigned char* rhs, std::size_t size) {
    while (size >= 64) {
        const auto a = vceqq_u8(vld1q_u8(lhs), vld1q_u8(rhs));
        const auto b = vceqq_u8(vld1q_u8(lhs + 16), vld1q_u8(rhs + 16));
        const auto c = vceqq_u8(vld1q_u8(lhs + 32), vld1q_u8(rhs + 32));
        const auto d = vceqq_u8(vld1q_u8(lhs + 48), vld1q_u8(rhs + 48));
        if (vminvq_u8(vandq_u8(vandq_u8(a, b), vandq_u8(c, d))) != 0xff) {
            return false;
        }
        lhs += 64;
        rhs += 64;
        size -= 64;
    }
    while (size >= 16) {
        if (vminvq_u8(vceqq_u8(vld1q_u8(lhs), vld1q_u8(rhs))) != 0xff) {
            return false;
        }
        lhs += 16;
        rhs += 16;
        size -= 16;
    }
    return EqualPortable(lhs, rhs, size);
}
#elif defined(_M_X64) || defined(__x86_64__)
inline bool EqualSse2(const unsigned char* lhs, const unsigned char* rhs, std::size_t size) {
    while (size >= 64) {
        const auto a = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lhs)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(rhs)));
        const auto b = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lhs + 16)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(rhs + 16)));
        const auto c = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lhs + 32)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(rhs + 32)));
        const auto d = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lhs + 48)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(rhs + 48)));
        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(a, b), _mm_and_si128(c, d))) != 0xffff) {
            return false;
        }
        lhs += 64;
        rhs += 64;
        size -= 64;
    }
    while (size >= 16) {
        const auto equal = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lhs)),
                                         _mm_loadu_si128(reinterpret_cast<const __m128i*>(rhs)));
        if (_mm_movemask_epi8(equal) != 0xffff) {
            return false;
        }
        lhs += 16;
        rhs += 16;
        size -= 16;
    }
    return EqualPortable(lhs, rhs, size);
}

// Keep AVX2 / AVX-512 instructions out of the baseline caller. GCC/Clang compile these
// functions for their target ISA only; MSVC explicit intrinsics need no global /arch setting.
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_MEMEQ_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_MEMEQ_TARGET(isa) __attribute__((target(isa), noinline))
#endif

NXEMU_MEMEQ_TARGET("avx2")
inline bool EqualAvx2(const unsigned char* lhs, const unsigned char* rhs, std::size_t size) {
    while (size >= 128) {
        const auto a = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rhs)));
        const auto b = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + 32)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rhs + 32)));
        const auto c = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + 64)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rhs + 64)));
        const auto d = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(lhs + 96)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(rhs + 96)));
        if (_mm256_movemask_epi8(_mm256_and_si256(_mm256_and_si256(a, b), _mm256_and_si256(c, d))) != -1) {
            _mm256_zeroupper();
            return false;
        }
        lhs += 128;
        rhs += 128;
        size -= 128;
    }
    _mm256_zeroupper();
    return EqualSse2(lhs, rhs, size);
}

NXEMU_MEMEQ_TARGET("avx512f,avx512bw")
inline bool EqualAvx512(const unsigned char* lhs, const unsigned char* rhs, std::size_t size) {
    while (size >= 256) {
        const __mmask64 m0 = _mm512_cmpneq_epi8_mask(_mm512_loadu_si512(lhs), _mm512_loadu_si512(rhs));
        const __mmask64 m1 = _mm512_cmpneq_epi8_mask(_mm512_loadu_si512(lhs + 64), _mm512_loadu_si512(rhs + 64));
        const __mmask64 m2 = _mm512_cmpneq_epi8_mask(_mm512_loadu_si512(lhs + 128), _mm512_loadu_si512(rhs + 128));
        const __mmask64 m3 = _mm512_cmpneq_epi8_mask(_mm512_loadu_si512(lhs + 192), _mm512_loadu_si512(rhs + 192));
        if ((m0 | m1 | m2 | m3) != 0) {
            _mm256_zeroupper();
            return false;
        }
        lhs += 256;
        rhs += 256;
        size -= 256;
    }
    while (size >= 64) {
        if (_mm512_cmpneq_epi8_mask(_mm512_loadu_si512(lhs), _mm512_loadu_si512(rhs)) != 0) {
            _mm256_zeroupper();
            return false;
        }
        lhs += 64;
        rhs += 64;
        size -= 64;
    }
    _mm256_zeroupper();
    return EqualSse2(lhs, rhs, size);
}
#undef NXEMU_MEMEQ_TARGET
#endif

inline Comparer SelectComparer() {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    // NEON is part of the AArch64 baseline.
    return EqualNeon;
#elif defined(_M_X64) || defined(__x86_64__)
    const Common::X64Simd::Features features = Common::X64Simd::DetectFeatures();
    if (features.avx512_no_downclock && features.avx512bw) {
        return EqualAvx512;
    }
    return features.avx2 ? EqualAvx2 : EqualSse2;
#else
    return EqualPortable;
#endif
}
} // namespace ReadbackDetail

inline bool ReadbackMemoryEqual(const unsigned char* lhs, const unsigned char* rhs,
                                std::size_t size) {
    static const auto comparer = ReadbackDetail::SelectComparer();
    return comparer(lhs, rhs, size);
}

namespace ReadbackDetail {
// Internal chunk loop: the caller has checked overlap and the whole-copy
// threshold. Parallel partitions retain comparison even below that threshold.
inline std::size_t CopyChunks(void* destination, const void* source, std::size_t size) {
    auto* dst = static_cast<unsigned char*>(destination);
    auto* src = static_cast<const unsigned char*>(source);
    std::size_t copied = 0;
    unsigned changed_run = 0;
    while (size) {
        const std::size_t chunk = std::min(size, std::size_t{64 * 1024});
        if (!ReadbackMemoryEqual(dst, src, chunk)) {
            if (++changed_run == 4) {
                std::memcpy(dst, src, size);
                return copied + size;
            }
            std::memcpy(dst, src, chunk);
            copied += chunk;
        } else {
            changed_run = 0;
        }
        dst += chunk;
        src += chunk;
        size -= chunk;
    }
    return copied;
}
} // namespace ReadbackDetail

// Compare actual bytes, never a hash. The caller must exclude concurrent writers,
// just as for memcpy. Dense changes switch back to the original bulk copy.
inline std::size_t CopyChangedMemory(void* destination, const void* source, std::size_t size) {
    if (!size) {
        return 0;
    }
    const auto dst_address = reinterpret_cast<std::uintptr_t>(destination);
    const auto src_address = reinterpret_cast<std::uintptr_t>(source);
    const auto distance = dst_address >= src_address ? dst_address - src_address
                                                     : src_address - dst_address;
    if (distance < size) {
        std::memmove(destination, source, size);
        return size;
    }
    if (size < 1024 * 1024) {
        std::memcpy(destination, source, size);
        return size;
    }
    return ReadbackDetail::CopyChunks(destination, source, size);
}

} // namespace Common
