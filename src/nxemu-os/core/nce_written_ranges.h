#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

namespace Core {

namespace nce_detail {

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
inline bool HasAvx2() noexcept {
    static const bool supported = []() noexcept {
#if defined(_MSC_VER)
        int regs[4]{};
        __cpuid(regs, 0);
        if (regs[0] < 7) return false;
        __cpuid(regs, 1);
        constexpr unsigned req = (1U << 26) | (1U << 27) | (1U << 28);
        if ((static_cast<unsigned>(regs[2]) & req) != req || (_xgetbv(0) & 6) != 6) return false;
        __cpuidex(regs, 7, 0);
        return (regs[1] & (1 << 5)) != 0;
#else
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2");
#endif
    }();
    return supported;
}

#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_NCE_TARGET(isa) __declspec(noinline)
#else
#define NXEMU_NCE_TARGET(isa) __attribute__((target(isa), noinline))
#endif

inline uint32_t DiffMask64WordsSse2(const uint8_t * a, const uint8_t * b) noexcept {
    const auto eq = [&](size_t off) {
        return _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(a + off)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + off)));
    };
    const uint32_t m =
        static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(eq(0)))) |
        (static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(eq(16)))) << 4) |
        (static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(eq(32)))) << 8) |
        (static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(eq(48)))) << 12);
    return m ^ 0xFFFFu;
}

NXEMU_NCE_TARGET("avx2")
inline uint32_t DiffMask64WordsAvx2(const uint8_t * a, const uint8_t * b) noexcept {
    const __m256i eq0 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a)),
                                           _mm256_loadu_si256(reinterpret_cast<const __m256i *>(b)));
    const __m256i eq1 = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + 32)),
                                           _mm256_loadu_si256(reinterpret_cast<const __m256i *>(b + 32)));
    const uint32_t m =
        (static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(eq0))) |
         (static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(eq1))) << 8)) ^
        0xFFFFu;
    _mm256_zeroupper();
    return m;
}

inline uint64_t MergeReadbackWordsSse2(uint8_t * page_ref, uint8_t * page_dst, uint64_t pos,
                                       uint64_t chunk_off, const uint8_t * src,
                                       uint64_t aligned_end) noexcept {
    for (; pos + 16 <= aligned_end; pos += 16) {
        const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i *>(page_dst + pos));
        const __m128i r = _mm_loadu_si128(reinterpret_cast<const __m128i *>(page_ref + pos));
        const __m128i s = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + (pos - chunk_off)));
        const __m128i eq = _mm_cmpeq_epi32(d, r);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(page_dst + pos),
                         _mm_or_si128(_mm_and_si128(eq, s), _mm_andnot_si128(eq, d)));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(page_ref + pos),
                         _mm_or_si128(_mm_and_si128(eq, s), _mm_andnot_si128(eq, r)));
    }
    return pos;
}

NXEMU_NCE_TARGET("avx2")
inline uint64_t MergeReadbackWordsAvx2(uint8_t * page_ref, uint8_t * page_dst, uint64_t pos,
                                       uint64_t chunk_off, const uint8_t * src,
                                       uint64_t aligned_end) noexcept {
    for (; pos + 32 <= aligned_end; pos += 32) {
        const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(page_dst + pos));
        const __m256i r = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(page_ref + pos));
        const __m256i s = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + (pos - chunk_off)));
        const __m256i eq = _mm256_cmpeq_epi32(d, r);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(page_dst + pos), _mm256_blendv_epi8(d, s, eq));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(page_ref + pos), _mm256_blendv_epi8(r, s, eq));
    }
    _mm256_zeroupper();
    return MergeReadbackWordsSse2(page_ref, page_dst, pos, chunk_off, src, aligned_end);
}
#undef NXEMU_NCE_TARGET
#endif

// Bit i (0..15) is 1 iff 4-byte word i differs between a and b. Zero means all 64 bytes match.
inline uint32_t DiffMask64Words(const uint8_t * a, const uint8_t * b) noexcept {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    const auto eq = [&](size_t off) {
        return vceqq_u32(vreinterpretq_u32_u8(vld1q_u8(a + off)),
                         vreinterpretq_u32_u8(vld1q_u8(b + off)));
    };
    const uint16x8_t lo = vcombine_u16(vmovn_u32(eq(0)), vmovn_u32(eq(16)));
    const uint16x8_t hi = vcombine_u16(vmovn_u32(eq(32)), vmovn_u32(eq(48)));
    const uint16_t w_lo[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    const uint16_t w_hi[8] = {256, 512, 1024, 2048, 4096, 8192, 16384, 32768};
    const uint16x8_t bits =
        vorrq_u16(vandq_u16(lo, vld1q_u16(w_lo)), vandq_u16(hi, vld1q_u16(w_hi)));
    return static_cast<uint32_t>(vaddvq_u16(bits)) ^ 0xFFFFu;
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    static const auto fn = HasAvx2() ? DiffMask64WordsAvx2 : DiffMask64WordsSse2;
    return fn(a, b);
#else
    if (std::memcmp(a, b, 64) == 0) {
        return 0;
    }
    uint32_t mask = 0;
    for (uint32_t w = 0; w < 16; ++w) {
        uint32_t wa, wb;
        std::memcpy(&wa, a + w * 4, 4);
        std::memcpy(&wb, b + w * 4, 4);
        mask |= static_cast<uint32_t>(wa != wb) << w;
    }
    return mask;
#endif
}

inline bool EqualBlock64(const uint8_t * a, const uint8_t * b) noexcept {
    return DiffMask64Words(a, b) == 0;
}
} // namespace nce_detail

// Calls func(offset, size) for each contiguous run of changed 4-byte words.
// Skip unchanged 64-byte blocks, but never merge across an unchanged word: it can
// contain a GPU write that has not been downloaded to guest memory yet.
template <typename Func>
void ForEachNceWrittenRange(const uint8_t * current, const uint8_t * snapshot, uint64_t page_size, Func && func)
{
    constexpr uint64_t granularity = 64;
    constexpr uint64_t word = 4;
    uint64_t begin = page_size;
    const auto finish = [&](uint64_t end) {
        if (begin != page_size) {
            func(begin, end - begin);
            begin = page_size;
        }
    };
    for (uint64_t block = 0; block < page_size;) {
        const uint64_t block_size = std::min(granularity, page_size - block);
        const uint64_t end = block + block_size;
        if (block_size == 64) {
            const uint32_t diff = nce_detail::DiffMask64Words(current + block, snapshot + block);
            if (diff == 0) {
                finish(block);
            } else if (diff == 0xFFFFu) {
                if (begin == page_size) {
                    begin = block;
                }
            } else {
                uint32_t w = 0;
                while (w < 16) {
                    const uint32_t shifted = diff >> w;
                    if (shifted == 0) {
                        finish(block + w * word);
                        break;
                    }
                    if ((shifted & 1u) == 0) {
                        finish(block + w * word);
                        w += static_cast<uint32_t>(std::countr_zero(shifted));
                    } else {
                        if (begin == page_size) {
                            begin = block + w * word;
                        }
                        const uint32_t run = static_cast<uint32_t>(std::countr_one(shifted));
                        w += run;
                        if (w < 16) {
                            finish(block + w * word);
                        }
                    }
                }
            }
        } else if (std::memcmp(current + block, snapshot + block, block_size) == 0) {
            finish(block);
        } else {
            for (uint64_t offset = block; offset < end;) {
                const uint64_t size = std::min(word, end - offset);
                bool same_word;
                if (size == 4) {
                    uint32_t cur_word;
                    uint32_t snap_word;
                    std::memcpy(&cur_word, current + offset, 4);
                    std::memcpy(&snap_word, snapshot + offset, 4);
                    same_word = (cur_word == snap_word);
                } else {
                    same_word = (std::memcmp(current + offset, snapshot + offset, size) == 0);
                }
                if (same_word) {
                    finish(offset);
                } else if (begin == page_size) {
                    begin = offset;
                }
                offset += size;
            }
        }
        block = end;
    }
    finish(page_size);
}

namespace nce_detail {
inline bool WordEquals(const uint8_t * a, const uint8_t * b) noexcept {
    uint32_t wa;
    uint32_t wb;
    std::memcpy(&wa, a, 4);
    std::memcpy(&wb, b, 4);
    return wa == wb;
}
} // namespace nce_detail

// Merges a GPU readback chunk [chunk_off, chunk_off + chunk_size) inside a page into
// page_dst and its CPU-fault snapshot page_ref using the same 4-byte aligned word
// granularity as ForEachNceWrittenRange. Any aligned 4-byte word where at least one
// byte differs from the snapshot is treated as CPU-owned and kept intact in both
// page_dst and page_ref so the subsequent flush reports the complete CPU word.
// Caller guarantees chunk_off + chunk_size <= page_size and page_size is a multiple of 4.
inline void MergeNceReadbackWords(uint8_t * page_ref, uint8_t * page_dst, uint64_t chunk_off, const uint8_t * src,
                                  uint64_t chunk_size) noexcept
{
    if (chunk_size == 0)
    {
        return;
    }
    const uint64_t chunk_end = chunk_off + chunk_size;
    const uint64_t span_begin = chunk_off & ~uint64_t{3};
    const uint64_t span_end = (chunk_end + 3) & ~uint64_t{3};

    // Fast path: no overlapping 4-byte word was modified by the CPU -> bulk copy.
    if (std::memcmp(page_dst + span_begin, page_ref + span_begin, span_end - span_begin) == 0)
    {
        std::memcpy(page_dst + chunk_off, src, chunk_size);
        std::memcpy(page_ref + chunk_off, src, chunk_size);
        return;
    }

    uint64_t pos = chunk_off;
    if ((pos & 3) != 0)
    {
        const uint64_t word_off = pos & ~uint64_t{3};
        const uint64_t partial_end = std::min(word_off + 4, chunk_end);
        const uint64_t partial_len = partial_end - pos;
        if (nce_detail::WordEquals(page_dst + word_off, page_ref + word_off))
        {
            std::memcpy(page_dst + pos, src + (pos - chunk_off), partial_len);
            std::memcpy(page_ref + pos, src + (pos - chunk_off), partial_len);
        }
        pos = partial_end;
    }

    const uint64_t aligned_end = chunk_end & ~uint64_t{3};
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    for (; pos + 16 <= aligned_end; pos += 16)
    {
        const uint32x4_t d = vreinterpretq_u32_u8(vld1q_u8(page_dst + pos));
        const uint32x4_t r = vreinterpretq_u32_u8(vld1q_u8(page_ref + pos));
        const uint32x4_t s = vreinterpretq_u32_u8(vld1q_u8(src + (pos - chunk_off)));
        const uint32x4_t eq = vceqq_u32(d, r);
        vst1q_u8(page_dst + pos, vreinterpretq_u8_u32(vbslq_u32(eq, s, d)));
        vst1q_u8(page_ref + pos, vreinterpretq_u8_u32(vbslq_u32(eq, s, r)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    static const auto merge_fn = nce_detail::HasAvx2() ? nce_detail::MergeReadbackWordsAvx2
                                                       : nce_detail::MergeReadbackWordsSse2;
    pos = merge_fn(page_ref, page_dst, pos, chunk_off, src, aligned_end);
#endif
    for (; pos + 4 <= aligned_end; pos += 4)
    {
        if (nce_detail::WordEquals(page_dst + pos, page_ref + pos))
        {
            std::memcpy(page_dst + pos, src + (pos - chunk_off), 4);
            std::memcpy(page_ref + pos, src + (pos - chunk_off), 4);
        }
    }

    if (pos < chunk_end)
    {
        const uint64_t tail_len = chunk_end - pos;
        if (nce_detail::WordEquals(page_dst + pos, page_ref + pos))
        {
            std::memcpy(page_dst + pos, src + (pos - chunk_off), tail_len);
            std::memcpy(page_ref + pos, src + (pos - chunk_off), tail_len);
        }
    }
}

// Multi-snapshot merge (page present in both nce_written and nce_flushing, or mapped via
// multiple CPU VA aliases): an aligned 4-byte word is untouched by the CPU iff all 4 bytes
// equal EVERY snapshot.
inline void MergeNceReadbackWordsMulti(uint8_t * const * page_refs, size_t ref_count, uint8_t * page_dst,
                                       uint64_t chunk_off, const uint8_t * src, uint64_t chunk_size) noexcept
{
    if (chunk_size == 0)
    {
        return;
    }
    if (ref_count == 1)
    {
        MergeNceReadbackWords(page_refs[0], page_dst, chunk_off, src, chunk_size);
        return;
    }
    const uint64_t chunk_end = chunk_off + chunk_size;
    const uint64_t span_begin = chunk_off & ~uint64_t{3};
    const uint64_t span_end = (chunk_end + 3) & ~uint64_t{3};

    bool all_equal = true;
    for (size_t k = 0; k < ref_count; ++k)
    {
        if (std::memcmp(page_dst + span_begin, page_refs[k] + span_begin, span_end - span_begin) != 0)
        {
            all_equal = false;
            break;
        }
    }
    if (all_equal)
    {
        std::memcpy(page_dst + chunk_off, src, chunk_size);
        for (size_t k = 0; k < ref_count; ++k)
        {
            std::memcpy(page_refs[k] + chunk_off, src, chunk_size);
        }
        return;
    }

    const auto word_untouched = [&](uint64_t word_off) noexcept {
        for (size_t k = 0; k < ref_count; ++k)
        {
            if (!nce_detail::WordEquals(page_dst + word_off, page_refs[k] + word_off))
            {
                return false;
            }
        }
        return true;
    };

    uint64_t pos = chunk_off;
    if ((pos & 3) != 0)
    {
        const uint64_t word_off = pos & ~uint64_t{3};
        const uint64_t partial_end = std::min(word_off + 4, chunk_end);
        const uint64_t partial_len = partial_end - pos;
        if (word_untouched(word_off))
        {
            std::memcpy(page_dst + pos, src + (pos - chunk_off), partial_len);
            for (size_t k = 0; k < ref_count; ++k)
            {
                std::memcpy(page_refs[k] + pos, src + (pos - chunk_off), partial_len);
            }
        }
        pos = partial_end;
    }

    const uint64_t aligned_end = chunk_end & ~uint64_t{3};
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    for (; pos + 16 <= aligned_end; pos += 16)
    {
        const uint32x4_t d = vreinterpretq_u32_u8(vld1q_u8(page_dst + pos));
        const uint32x4_t s = vreinterpretq_u32_u8(vld1q_u8(src + (pos - chunk_off)));
        uint32x4_t eq = vdupq_n_u32(0xFFFFFFFFu);
        for (size_t k = 0; k < ref_count; ++k)
        {
            const uint32x4_t rk = vreinterpretq_u32_u8(vld1q_u8(page_refs[k] + pos));
            eq = vandq_u32(eq, vceqq_u32(d, rk));
        }
        vst1q_u8(page_dst + pos, vreinterpretq_u8_u32(vbslq_u32(eq, s, d)));
        for (size_t k = 0; k < ref_count; ++k)
        {
            const uint32x4_t rk = vreinterpretq_u32_u8(vld1q_u8(page_refs[k] + pos));
            vst1q_u8(page_refs[k] + pos, vreinterpretq_u8_u32(vbslq_u32(eq, s, rk)));
        }
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
    for (; pos + 16 <= aligned_end; pos += 16)
    {
        const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i *>(page_dst + pos));
        const __m128i s = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + (pos - chunk_off)));
        __m128i eq = _mm_cmpeq_epi32(d, d);
        for (size_t k = 0; k < ref_count; ++k)
        {
            const __m128i rk = _mm_loadu_si128(reinterpret_cast<const __m128i *>(page_refs[k] + pos));
            eq = _mm_and_si128(eq, _mm_cmpeq_epi32(d, rk));
        }
        _mm_storeu_si128(reinterpret_cast<__m128i *>(page_dst + pos),
                         _mm_or_si128(_mm_and_si128(eq, s), _mm_andnot_si128(eq, d)));
        for (size_t k = 0; k < ref_count; ++k)
        {
            const __m128i rk = _mm_loadu_si128(reinterpret_cast<const __m128i *>(page_refs[k] + pos));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(page_refs[k] + pos),
                             _mm_or_si128(_mm_and_si128(eq, s), _mm_andnot_si128(eq, rk)));
        }
    }
#endif
    for (; pos + 4 <= aligned_end; pos += 4)
    {
        if (word_untouched(pos))
        {
            std::memcpy(page_dst + pos, src + (pos - chunk_off), 4);
            for (size_t k = 0; k < ref_count; ++k)
            {
                std::memcpy(page_refs[k] + pos, src + (pos - chunk_off), 4);
            }
        }
    }

    if (pos < chunk_end)
    {
        const uint64_t tail_len = chunk_end - pos;
        if (word_untouched(pos))
        {
            std::memcpy(page_dst + pos, src + (pos - chunk_off), tail_len);
            for (size_t k = 0; k < ref_count; ++k)
            {
                std::memcpy(page_refs[k] + pos, src + (pos - chunk_off), tail_len);
            }
        }
    }
}

} // namespace Core
