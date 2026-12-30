// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <utility>

#include "module_common/formatter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/resample/downmix_6ch_to_2ch.h"

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "common/x64/cpu_detect.h"
#include <immintrin.h>
#endif

namespace
{
// Q16 FixedPoint::to_int rounds by adding floor(frac/2) before shifting right by 16,
// which is bit-exact with adding floor(2^16 / 3) = 21845 before shifting right by 16.
constexpr int64_t Q16Bias = (int64_t{1} << 16) / 3;

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
inline uint32_t DownMix6chTo2chNeon(int32_t * out_fl, int32_t * out_fr, const int32_t * in_fl,
                                    const int32_t * in_fr, const int32_t * in_c, const int32_t * in_lfe,
                                    const int32_t * in_bl, const int32_t * in_br, uint32_t count,
                                    int32_t c0, int32_t c1, int32_t c2, int32_t c3) noexcept
{
    const int64x2_t bias = vdupq_n_s64(Q16Bias);
    const int32x2_t vc0 = vdup_n_s32(c0);
    const int32x2_t vc1 = vdup_n_s32(c1);
    const int32x2_t vc2 = vdup_n_s32(c2);
    const int32x2_t vc3 = vdup_n_s32(c3);
    const uint32_t end = count & ~3U;
    for (uint32_t i = 0; i < end; i += 4)
    {
        const int32x4_t c = vld1q_s32(in_c + i);
        const int32x4_t lfe = vld1q_s32(in_lfe + i);
        const int32x4_t fl = vld1q_s32(in_fl + i);
        const int32x4_t fr = vld1q_s32(in_fr + i);
        const int32x4_t bl = vld1q_s32(in_bl + i);
        const int32x4_t br = vld1q_s32(in_br + i);

        const int64x2_t shared_lo = vmlal_s32(vmlal_s32(bias, vget_low_s32(c), vc1), vget_low_s32(lfe), vc2);
        const int64x2_t shared_hi = vmlal_s32(vmlal_s32(bias, vget_high_s32(c), vc1), vget_high_s32(lfe), vc2);

        const int64x2_t l_lo = vmlal_s32(vmlal_s32(shared_lo, vget_low_s32(fl), vc0), vget_low_s32(bl), vc3);
        const int64x2_t l_hi = vmlal_s32(vmlal_s32(shared_hi, vget_high_s32(fl), vc0), vget_high_s32(bl), vc3);
        const int64x2_t r_lo = vmlal_s32(vmlal_s32(shared_lo, vget_low_s32(fr), vc0), vget_low_s32(br), vc3);
        const int64x2_t r_hi = vmlal_s32(vmlal_s32(shared_hi, vget_high_s32(fr), vc0), vget_high_s32(br), vc3);

        vst1q_s32(out_fl + i, vshrn_high_n_s64(vshrn_n_s64(l_lo, 16), l_hi, 16));
        vst1q_s32(out_fr + i, vshrn_high_n_s64(vshrn_n_s64(r_lo, 16), r_hi, 16));
    }
    return end;
}
#elif defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_DOWNMIX_ISA(isa) __declspec(noinline)
#else
#define NXEMU_DOWNMIX_ISA(isa) __attribute__((target(isa), noinline))
#endif

NXEMU_DOWNMIX_ISA("sse4.1")
inline uint32_t DownMix6chTo2chSse41(int32_t * out_fl, int32_t * out_fr, const int32_t * in_fl,
                                     const int32_t * in_fr, const int32_t * in_c, const int32_t * in_lfe,
                                     const int32_t * in_bl, const int32_t * in_br, uint32_t count,
                                     int32_t c0, int32_t c1, int32_t c2, int32_t c3) noexcept
{
    const __m128i bias = _mm_set1_epi64x(Q16Bias);
    const __m128i vc0 = _mm_set1_epi32(c0);
    const __m128i vc1 = _mm_set1_epi32(c1);
    const __m128i vc2 = _mm_set1_epi32(c2);
    const __m128i vc3 = _mm_set1_epi32(c3);
    const uint32_t end = count & ~3U;
    for (uint32_t i = 0; i < end; i += 4)
    {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in_c + i));
        const __m128i lfe = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in_lfe + i));
        const __m128i fl = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in_fl + i));
        const __m128i fr = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in_fr + i));
        const __m128i bl = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in_bl + i));
        const __m128i br = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in_br + i));

        const __m128i sh_even = _mm_add_epi64(
            _mm_add_epi64(bias, _mm_mul_epi32(c, vc1)), _mm_mul_epi32(lfe, vc2));
        const __m128i sh_odd = _mm_add_epi64(
            _mm_add_epi64(bias, _mm_mul_epi32(_mm_srli_epi64(c, 32), vc1)),
            _mm_mul_epi32(_mm_srli_epi64(lfe, 32), vc2));

        const __m128i l_even = _mm_add_epi64(
            _mm_add_epi64(sh_even, _mm_mul_epi32(fl, vc0)), _mm_mul_epi32(bl, vc3));
        const __m128i l_odd = _mm_add_epi64(
            _mm_add_epi64(sh_odd, _mm_mul_epi32(_mm_srli_epi64(fl, 32), vc0)),
            _mm_mul_epi32(_mm_srli_epi64(bl, 32), vc3));

        const __m128i r_even = _mm_add_epi64(
            _mm_add_epi64(sh_even, _mm_mul_epi32(fr, vc0)), _mm_mul_epi32(br, vc3));
        const __m128i r_odd = _mm_add_epi64(
            _mm_add_epi64(sh_odd, _mm_mul_epi32(_mm_srli_epi64(fr, 32), vc0)),
            _mm_mul_epi32(_mm_srli_epi64(br, 32), vc3));

        const __m128i left = _mm_blend_epi16(_mm_srli_epi64(l_even, 16), _mm_slli_epi64(l_odd, 16), 0xcc);
        const __m128i right = _mm_blend_epi16(_mm_srli_epi64(r_even, 16), _mm_slli_epi64(r_odd, 16), 0xcc);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out_fl + i), left);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out_fr + i), right);
    }
    return end;
}

NXEMU_DOWNMIX_ISA("avx2")
inline uint32_t DownMix6chTo2chAvx2(int32_t * out_fl, int32_t * out_fr, const int32_t * in_fl,
                                    const int32_t * in_fr, const int32_t * in_c, const int32_t * in_lfe,
                                    const int32_t * in_bl, const int32_t * in_br, uint32_t count,
                                    int32_t c0, int32_t c1, int32_t c2, int32_t c3) noexcept
{
    const __m256i bias = _mm256_set1_epi64x(Q16Bias);
    const __m256i vc0 = _mm256_set1_epi32(c0);
    const __m256i vc1 = _mm256_set1_epi32(c1);
    const __m256i vc2 = _mm256_set1_epi32(c2);
    const __m256i vc3 = _mm256_set1_epi32(c3);
    const uint32_t end = count & ~7U;
    for (uint32_t i = 0; i < end; i += 8)
    {
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_c + i));
        const __m256i lfe = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_lfe + i));
        const __m256i fl = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_fl + i));
        const __m256i fr = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_fr + i));
        const __m256i bl = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_bl + i));
        const __m256i br = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_br + i));

        const __m256i sh_even = _mm256_add_epi64(
            _mm256_add_epi64(bias, _mm256_mul_epi32(c, vc1)), _mm256_mul_epi32(lfe, vc2));
        const __m256i sh_odd = _mm256_add_epi64(
            _mm256_add_epi64(bias, _mm256_mul_epi32(_mm256_srli_epi64(c, 32), vc1)),
            _mm256_mul_epi32(_mm256_srli_epi64(lfe, 32), vc2));

        const __m256i l_even = _mm256_add_epi64(
            _mm256_add_epi64(sh_even, _mm256_mul_epi32(fl, vc0)), _mm256_mul_epi32(bl, vc3));
        const __m256i l_odd = _mm256_add_epi64(
            _mm256_add_epi64(sh_odd, _mm256_mul_epi32(_mm256_srli_epi64(fl, 32), vc0)),
            _mm256_mul_epi32(_mm256_srli_epi64(bl, 32), vc3));

        const __m256i r_even = _mm256_add_epi64(
            _mm256_add_epi64(sh_even, _mm256_mul_epi32(fr, vc0)), _mm256_mul_epi32(br, vc3));
        const __m256i r_odd = _mm256_add_epi64(
            _mm256_add_epi64(sh_odd, _mm256_mul_epi32(_mm256_srli_epi64(fr, 32), vc0)),
            _mm256_mul_epi32(_mm256_srli_epi64(br, 32), vc3));

        const __m256i left = _mm256_blend_epi32(_mm256_srli_epi64(l_even, 16), _mm256_slli_epi64(l_odd, 16), 0xaa);
        const __m256i right = _mm256_blend_epi32(_mm256_srli_epi64(r_even, 16), _mm256_slli_epi64(r_odd, 16), 0xaa);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_fl + i), left);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_fr + i), right);
    }
    _mm256_zeroupper();
    return end;
}
#undef NXEMU_DOWNMIX_ISA
#endif
} // namespace

void DownMix6chTo2chCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("DownMix6chTo2chCommand\n\tinputs:  ");
    for (uint32_t i = 0; i < MaxChannels; i++)
    {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n\toutputs: ";
    for (uint32_t i = 0; i < MaxChannels; i++)
    {
        string += fmt::format("{:02X}, ", outputs[i]);
    }
    string += "\n";
}

void DownMix6chTo2chCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> in_front_left{processor.mix_buffers.subspan(inputs[0] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> in_front_right{processor.mix_buffers.subspan(inputs[1] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> in_center{processor.mix_buffers.subspan(inputs[2] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> in_lfe{processor.mix_buffers.subspan(inputs[3] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> in_back_left{processor.mix_buffers.subspan(inputs[4] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> in_back_right{processor.mix_buffers.subspan(inputs[5] * processor.sample_count, processor.sample_count)};

    std::span<int32_t> out_front_left{processor.mix_buffers.subspan(outputs[0] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> out_front_right{processor.mix_buffers.subspan(outputs[1] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> out_center{processor.mix_buffers.subspan(outputs[2] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> out_lfe{processor.mix_buffers.subspan(outputs[3] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> out_back_left{processor.mix_buffers.subspan(outputs[4] * processor.sample_count, processor.sample_count)};
    std::span<int32_t> out_back_right{processor.mix_buffers.subspan(outputs[5] * processor.sample_count, processor.sample_count)};

    uint32_t i = 0;
    const int64_t r0 = down_mix_coeff[0].to_raw();
    const int64_t r1 = down_mix_coeff[1].to_raw();
    const int64_t r2 = down_mix_coeff[2].to_raw();
    const int64_t r3 = down_mix_coeff[3].to_raw();
    const bool coeffs_fit_i32 = std::in_range<int32_t>(r0) && std::in_range<int32_t>(r1) &&
                                std::in_range<int32_t>(r2) && std::in_range<int32_t>(r3);
    if (coeffs_fit_i32)
    {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
        i = DownMix6chTo2chNeon(out_front_left.data(), out_front_right.data(), in_front_left.data(),
                                in_front_right.data(), in_center.data(), in_lfe.data(),
                                in_back_left.data(), in_back_right.data(), processor.sample_count,
                                static_cast<int32_t>(r0), static_cast<int32_t>(r1),
                                static_cast<int32_t>(r2), static_cast<int32_t>(r3));
#elif defined(__x86_64__) || defined(_M_X64)
        using Kernel = uint32_t (*)(int32_t *, int32_t *, const int32_t *, const int32_t *,
                                    const int32_t *, const int32_t *, const int32_t *,
                                    const int32_t *, uint32_t, int32_t, int32_t, int32_t, int32_t) noexcept;
        static const Kernel kernel = []() noexcept -> Kernel {
            const Common::CPUCaps & caps = Common::GetCPUCaps();
            if (caps.avx2) return DownMix6chTo2chAvx2;
            if (caps.sse4_1) return DownMix6chTo2chSse41;
            return nullptr;
        }();
        if (kernel != nullptr)
        {
            i = kernel(out_front_left.data(), out_front_right.data(), in_front_left.data(),
                       in_front_right.data(), in_center.data(), in_lfe.data(),
                       in_back_left.data(), in_back_right.data(), processor.sample_count,
                       static_cast<int32_t>(r0), static_cast<int32_t>(r1),
                       static_cast<int32_t>(r2), static_cast<int32_t>(r3));
        }
#endif
    }

    for (; i < processor.sample_count; i++)
    {
        const int32_t left_sample{(in_front_left[i] * down_mix_coeff[0] + in_center[i] * down_mix_coeff[1] + in_lfe[i] * down_mix_coeff[2] + in_back_left[i] * down_mix_coeff[3]).to_int()};

        const int32_t right_sample{(in_front_right[i] * down_mix_coeff[0] + in_center[i] * down_mix_coeff[1] + in_lfe[i] * down_mix_coeff[2] + in_back_right[i] * down_mix_coeff[3]).to_int()};

        out_front_left[i] = left_sample;
        out_front_right[i] = right_sample;
    }

    std::memset(out_center.data(), 0, out_center.size_bytes());
    std::memset(out_lfe.data(), 0, out_lfe.size_bytes());
    std::memset(out_back_left.data(), 0, out_back_left.size_bytes());
    std::memset(out_back_right.data(), 0, out_back_right.size_bytes());
}

bool DownMix6chTo2chCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
