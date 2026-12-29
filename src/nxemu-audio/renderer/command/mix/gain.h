// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "nxemu-audio/renderer/fixed_point.h"
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string_view>
#include <utility>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "nxemu-audio/renderer/simd_x64.h"
#endif

namespace AudioCore::Renderer
{
namespace GainDetail
{

// Multiplying an integral sample by the raw gain already gives the product
// in Q format. FixedPoint::to_int increments the integer part when the
// fractional residue f satisfies f + floor(f/2) >= 2^Q. Equivalently, add
// floor(2^Q / 3) before shifting. This also holds for negative samples.
template <size_t Q>
inline constexpr uint64_t Bias = (uint64_t{1} << Q) / 3;

template <size_t Q, bool Accumulate>
inline int32_t Portable(int32_t * output, const int32_t * input, uint32_t count, uint64_t gain, uint64_t step)
{
    int32_t last = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        // Only bits Q..Q+31 reach the guest. Keep wraparound well defined.
        const uint64_t product = static_cast<uint64_t>(input[i]) * gain;
        last = static_cast<int32_t>((product + Bias<Q>) >> Q);
        if constexpr (Accumulate)
        {
            output[i] = static_cast<int32_t>(static_cast<uint32_t>(output[i]) + static_cast<uint32_t>(last));
        }
        else
        {
            output[i] = last;
        }
        gain += step;
    }
    return last;
}

using Kernel = int32_t (*)(int32_t *, const int32_t *, uint32_t, int32_t, int32_t);

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
template <size_t Q, bool Accumulate>
inline int32_t Neon(int32_t * out, const int32_t * in, uint32_t count, int32_t start, int32_t step)
{
    const auto bias = vdupq_n_s64(Bias<Q>);
    const auto delta = vdupq_n_s32(step);
    const int32_t lane_init[4] = {0, 1, 2, 3};
    auto gain = vmlaq_s32(vdupq_n_s32(start), delta, vld1q_s32(lane_init));
    const auto advance = vshlq_n_s32(delta, 2);
    int32x4_t last{};
    const uint32_t end = count & ~3U;
    for (uint32_t i = 0; i < end; i += 4)
    {
        const auto samples = vld1q_s32(in + i);
        const auto lo = vmlal_s32(bias, vget_low_s32(samples), vget_low_s32(gain));
        const auto hi = vmlal_high_s32(bias, samples, gain);
        last = vshrn_high_n_s64(vshrn_n_s64(lo, Q), hi, Q);
        auto result = last;
        if constexpr (Accumulate) result = vaddq_s32(result, vld1q_s32(out + i));
        vst1q_s32(out + i, result);
        gain = vaddq_s32(gain, advance);
    }
    if (end == count) return vgetq_lane_s32(last, 3);
    return Portable<Q, Accumulate>(out + end, in + end, count - end,
                                   static_cast<int64_t>(start) + static_cast<int64_t>(step) * end, step);
}
#elif defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_GAIN_ISA(isa) __declspec(noinline)
#else
#define NXEMU_GAIN_ISA(isa) __attribute__((target(isa), noinline))
#endif

// 128-bit SSE4.1 kernel for x64 CPUs without AVX2.
template <size_t Q, bool Accumulate>
NXEMU_GAIN_ISA("sse4.1")
inline int32_t Sse41(int32_t * out, const int32_t * in, uint32_t count, int32_t start, int32_t step)
{
    const auto bias = _mm_set1_epi64x(Bias<Q>);
    const auto delta = _mm_set1_epi32(step);
    const auto lanes = _mm_setr_epi32(0, 1, 2, 3);
    auto gain = _mm_add_epi32(_mm_set1_epi32(start), _mm_mullo_epi32(lanes, delta));
    const auto advance = _mm_slli_epi32(delta, 2);
    auto last = _mm_setzero_si128();
    const uint32_t end = count & ~3U;
    for (uint32_t i = 0; i < end; i += 4)
    {
        const auto samples = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i));
        const auto even = _mm_mul_epi32(samples, gain);
        const auto odd = _mm_mul_epi32(_mm_srli_epi64(samples, 32),
                                       _mm_srli_epi64(gain, 32));
        const auto lo = _mm_srli_epi64(_mm_add_epi64(even, bias), Q);
        const auto hi = _mm_slli_epi64(_mm_add_epi64(odd, bias), 32 - Q);
        last = _mm_blend_epi16(lo, hi, 0xcc);
        auto * dst = reinterpret_cast<__m128i *>(out + i);
        auto result = last;
        if constexpr (Accumulate) result = _mm_add_epi32(result, _mm_loadu_si128(dst));
        _mm_storeu_si128(dst, result);
        gain = _mm_add_epi32(gain, advance);
    }
    if (end == count) return _mm_extract_epi32(last, 3);
    return Portable<Q, Accumulate>(out + end, in + end, count - end,
                                   static_cast<int64_t>(start) + static_cast<int64_t>(step) * end, step);
}

// PMULDQ multiplies the even lanes. Shift the odd operands into place,
// then combine the selected 32 bits of each product in the original order.
template <size_t Q, bool Accumulate>
NXEMU_GAIN_ISA("avx2")
inline int32_t Avx2(int32_t * out, const int32_t * in, uint32_t count, int32_t start, int32_t step)
{
    const auto bias = _mm256_set1_epi64x(Bias<Q>);
    const auto delta = _mm256_set1_epi32(step);
    const auto lanes = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    auto gain = _mm256_add_epi32(_mm256_set1_epi32(start), _mm256_mullo_epi32(lanes, delta));
    const auto advance = _mm256_slli_epi32(delta, 3);
    auto last = _mm256_setzero_si256();
    const uint32_t end = count & ~7U;
    for (uint32_t i = 0; i < end; i += 8)
    {
        const auto samples = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in + i));
        const auto even = _mm256_mul_epi32(samples, gain);
        const auto odd = _mm256_mul_epi32(_mm256_srli_epi64(samples, 32),
                                          _mm256_srli_epi64(gain, 32));
        const auto lo = _mm256_srli_epi64(_mm256_add_epi64(even, bias), Q);
        const auto hi = _mm256_slli_epi64(_mm256_add_epi64(odd, bias), 32 - Q);
        last = _mm256_blend_epi32(lo, hi, 0xaa);
        auto * dst = reinterpret_cast<__m256i *>(out + i);
        auto result = last;
        if constexpr (Accumulate) result = _mm256_add_epi32(result, _mm256_loadu_si256(dst));
        _mm256_storeu_si256(dst, result);
        gain = _mm256_add_epi32(gain, advance);
    }
    if (end == count)
    {
        const int32_t tail = _mm256_extract_epi32(last, 7);
        _mm256_zeroupper();
        return tail;
    }
    _mm256_zeroupper();
    return Portable<Q, Accumulate>(out + end, in + end, count - end,
                                   static_cast<int64_t>(start) + static_cast<int64_t>(step) * end, step);
}
#undef NXEMU_GAIN_ISA
#endif

template <size_t Q, bool Accumulate>
inline Kernel Select()
{
    const auto * setting = std::getenv("NXEMU_AUDIO_SIMD");
    const std::string_view mode = setting ? setting : "";
    if (mode == "portable") return nullptr;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    return Neon<Q, Accumulate>;
#elif defined(__x86_64__) || defined(_M_X64)
    const auto features = AudioCore::Renderer::X64Simd::DetectFeatures();
    if (mode == "sse41" && features.sse41) return Sse41<Q, Accumulate>;
    if (features.avx2) return Avx2<Q, Accumulate>;
    if (features.sse41) return Sse41<Q, Accumulate>;
#endif
    return nullptr;
}
} // namespace GainDetail

template <size_t Q, bool Accumulate>
inline int32_t ApplyGain(std::span<int32_t> output, std::span<const int32_t> input, float volume, float ramp,
                         uint32_t count)
{
    static_assert(Q == 15 || Q == 23);
    using Fixed = Common::FixedPoint<64 - Q, Q>;
    const int64_t start = Fixed{volume}.to_raw();
    const int64_t step = Fixed{ramp}.to_raw();
    static const auto kernel = GainDetail::Select<Q, Accumulate>();
    // Mixer channels are disjoint or exactly in place. Retain forward
    // scalar semantics even for a caller passing partially overlapping spans.
    const auto distance = reinterpret_cast<uintptr_t>(output.data()) -
                          reinterpret_cast<uintptr_t>(input.data());
    if (kernel && count >= 8 && (distance == 0 || distance >= sizeof(int32_t) * count) &&
        std::in_range<int32_t>(start) && std::in_range<int32_t>(step) &&
        std::in_range<int32_t>(start + step * count))
    {
        return kernel(output.data(), input.data(), count, static_cast<int32_t>(start),
                      static_cast<int32_t>(step));
    }
    return GainDetail::Portable<Q, Accumulate>(output.data(), input.data(), count, start, step);
}

} // namespace AudioCore::Renderer
