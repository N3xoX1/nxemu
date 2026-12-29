// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include "nxemu-audio/renderer/simd_x64.h"
#endif

#include "module_common/formatter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/light_limiter.h"

namespace
{
constexpr uint32_t LIMITER_BLOCK_SAMPLES = 256;

using LimiterScaleKernel = int64_t (*)(const int32_t *, int64_t *, int64_t *, uint32_t, int32_t);

inline int64_t LimiterScalePortable(const int32_t * in, int64_t * out_sample, int64_t * out_abs,
                                    uint32_t count, int32_t gain_raw) noexcept
{
    const int64_t g = gain_raw;
    int64_t max_abs = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const int64_t s = (static_cast<int64_t>(in[i]) * g) >> 15;
        const int64_t a = s < 0 ? -s : s;
        out_sample[i] = s;
        out_abs[i] = a;
        if (a > max_abs)
        {
            max_abs = a;
        }
    }
    return max_abs;
}

#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
inline int64_t LimiterScaleNeon(const int32_t * in, int64_t * out_sample, int64_t * out_abs,
                                uint32_t count, int32_t gain_raw) noexcept
{
    const int32x2_t vg = vdup_n_s32(gain_raw);
    int64x2_t vmax = vdupq_n_s64(0);
    uint32_t i = 0;
    for (; i + 4 <= count; i += 4)
    {
        const int32x4_t x = vld1q_s32(in + i);
        const int64x2_t s0 = vshrq_n_s64(vmull_s32(vget_low_s32(x), vg), 15);
        const int64x2_t s1 = vshrq_n_s64(vmull_s32(vget_high_s32(x), vg), 15);
        const int64x2_t a0 = vabsq_s64(s0);
        const int64x2_t a1 = vabsq_s64(s1);
        vst1q_s64(out_sample + i, s0);
        vst1q_s64(out_sample + i + 2, s1);
        vst1q_s64(out_abs + i, a0);
        vst1q_s64(out_abs + i + 2, a1);
        const int64x2_t pair_max = vbslq_s64(vcgtq_s64(a0, a1), a0, a1);
        vmax = vbslq_s64(vcgtq_s64(pair_max, vmax), pair_max, vmax);
    }
    int64_t max_abs = (std::max)(vgetq_lane_s64(vmax, 0), vgetq_lane_s64(vmax, 1));
    if (i < count)
    {
        max_abs = (std::max)(max_abs, LimiterScalePortable(in + i, out_sample + i, out_abs + i,
                                                           count - i, gain_raw));
    }
    return max_abs;
}
#elif defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER) && !defined(__clang__)
#define NXEMU_LIMITER_ISA(isa) __declspec(noinline)
#else
#define NXEMU_LIMITER_ISA(isa) __attribute__((target(isa), noinline))
#endif

NXEMU_LIMITER_ISA("sse4.2")
inline int64_t LimiterScaleSse42(const int32_t * in, int64_t * out_sample, int64_t * out_abs,
                                 uint32_t count, int32_t gain_raw) noexcept
{
    const __m128i vg = _mm_set1_epi32(gain_raw);
    const __m128i zero = _mm_setzero_si128();
    __m128i vmax = zero;
    uint32_t i = 0;
    for (; i + 4 <= count; i += 4)
    {
        const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i));
        const __m128i p_even = _mm_mul_epi32(x, vg);
        const __m128i p_odd = _mm_mul_epi32(_mm_srli_epi64(x, 32), vg);

        const __m128i sign_e = _mm_cmpgt_epi64(zero, p_even);
        const __m128i s_even = _mm_or_si128(_mm_srli_epi64(p_even, 15), _mm_slli_epi64(sign_e, 49));
        const __m128i a_even = _mm_sub_epi64(_mm_xor_si128(s_even, sign_e), sign_e);

        const __m128i sign_o = _mm_cmpgt_epi64(zero, p_odd);
        const __m128i s_odd = _mm_or_si128(_mm_srli_epi64(p_odd, 15), _mm_slli_epi64(sign_o, 49));
        const __m128i a_odd = _mm_sub_epi64(_mm_xor_si128(s_odd, sign_o), sign_o);

        _mm_storeu_si128(reinterpret_cast<__m128i *>(out_sample + i), _mm_unpacklo_epi64(s_even, s_odd));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out_sample + i + 2), _mm_unpackhi_epi64(s_even, s_odd));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out_abs + i), _mm_unpacklo_epi64(a_even, a_odd));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out_abs + i + 2), _mm_unpackhi_epi64(a_even, a_odd));

        const __m128i gt_eo = _mm_cmpgt_epi64(a_even, a_odd);
        const __m128i pair_max = _mm_blendv_epi8(a_odd, a_even, gt_eo);
        const __m128i gt_max = _mm_cmpgt_epi64(pair_max, vmax);
        vmax = _mm_blendv_epi8(vmax, pair_max, gt_max);
    }
    alignas(16) int64_t tmp[2];
    _mm_store_si128(reinterpret_cast<__m128i *>(tmp), vmax);
    int64_t max_abs = (std::max)(tmp[0], tmp[1]);
    if (i < count)
    {
        max_abs = (std::max)(max_abs, LimiterScalePortable(in + i, out_sample + i, out_abs + i,
                                                           count - i, gain_raw));
    }
    return max_abs;
}

NXEMU_LIMITER_ISA("avx2")
inline int64_t LimiterScaleAvx2(const int32_t * in, int64_t * out_sample, int64_t * out_abs,
                                uint32_t count, int32_t gain_raw) noexcept
{
    const __m256i vg = _mm256_set1_epi32(gain_raw);
    const __m256i zero = _mm256_setzero_si256();
    __m256i vmax = zero;
    uint32_t i = 0;
    for (; i + 8 <= count; i += 8)
    {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in + i));
        const __m256i p_even = _mm256_mul_epi32(x, vg);
        const __m256i p_odd = _mm256_mul_epi32(_mm256_srli_epi64(x, 32), vg);

        const __m256i sign_e = _mm256_cmpgt_epi64(zero, p_even);
        const __m256i s_even = _mm256_or_si256(_mm256_srli_epi64(p_even, 15), _mm256_slli_epi64(sign_e, 49));
        const __m256i a_even = _mm256_sub_epi64(_mm256_xor_si256(s_even, sign_e), sign_e);

        const __m256i sign_o = _mm256_cmpgt_epi64(zero, p_odd);
        const __m256i s_odd = _mm256_or_si256(_mm256_srli_epi64(p_odd, 15), _mm256_slli_epi64(sign_o, 49));
        const __m256i a_odd = _mm256_sub_epi64(_mm256_xor_si256(s_odd, sign_o), sign_o);

        const __m256i s_u0 = _mm256_unpacklo_epi64(s_even, s_odd);
        const __m256i s_u1 = _mm256_unpackhi_epi64(s_even, s_odd);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_sample + i), _mm256_permute2x128_si256(s_u0, s_u1, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_sample + i + 4), _mm256_permute2x128_si256(s_u0, s_u1, 0x31));

        const __m256i a_u0 = _mm256_unpacklo_epi64(a_even, a_odd);
        const __m256i a_u1 = _mm256_unpackhi_epi64(a_even, a_odd);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_abs + i), _mm256_permute2x128_si256(a_u0, a_u1, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_abs + i + 4), _mm256_permute2x128_si256(a_u0, a_u1, 0x31));

        const __m256i gt_eo = _mm256_cmpgt_epi64(a_even, a_odd);
        const __m256i pair_max = _mm256_blendv_epi8(a_odd, a_even, gt_eo);
        const __m256i gt_max = _mm256_cmpgt_epi64(pair_max, vmax);
        vmax = _mm256_blendv_epi8(vmax, pair_max, gt_max);
    }
    alignas(32) int64_t tmp[4];
    _mm256_store_si256(reinterpret_cast<__m256i *>(tmp), vmax);
    _mm256_zeroupper();
    int64_t max_abs = (std::max)((std::max)(tmp[0], tmp[1]), (std::max)(tmp[2], tmp[3]));
    if (i < count)
    {
        max_abs = (std::max)(max_abs, LimiterScalePortable(in + i, out_sample + i, out_abs + i,
                                                           count - i, gain_raw));
    }
    return max_abs;
}
#undef NXEMU_LIMITER_ISA
#endif

LimiterScaleKernel SelectLimiterScaleKernel() noexcept
{
    const auto * setting = std::getenv("NXEMU_AUDIO_SIMD");
    const std::string_view mode = setting ? setting : "";
    if (mode == "portable")
    {
        return LimiterScalePortable;
    }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
    return LimiterScaleNeon;
#elif defined(__x86_64__) || defined(_M_X64)
    const auto features = AudioCore::Renderer::X64Simd::DetectFeatures();
    if (mode == "sse42" && features.sse42)
    {
        return LimiterScaleSse42;
    }
    if (features.avx2)
    {
        return LimiterScaleAvx2;
    }
    if (features.sse42)
    {
        return LimiterScaleSse42;
    }
#endif
    return LimiterScalePortable;
}
} // namespace

static void UpdateLightLimiterEffectParameter(const LightLimiterParameterVersion2 & params, LightLimiterState & state)
{
}

static void InitializeLightLimiterEffect(const LightLimiterParameterVersion2 & params, LightLimiterState & state, const CpuAddr workbuffer)
{
    state = {};
    state.samples_average.fill(0.0f);
    state.compression_gain.fill(1.0f);
    state.look_ahead_sample_offsets.fill(0);
    for (uint32_t i = 0; i < params.channel_count; i++)
    {
        state.look_ahead_sample_buffers[i].resize(params.look_ahead_samples_max, 0.0f);
    }
}

static double ReciprocalEstimate(double a)
{
    int32_t q, s;
    double r;
    q = (int32_t)(a * 512.0);              /* a in units of 1/512 rounded down */
    r = 1.0 / (((double)q + 0.5) / 512.0); /* reciprocal r */
    s = (int32_t)(256.0 * r + 0.5);        /* r in units of 1/256 rounded to nearest */
    return ((double)s / 256.0);
}

static void ApplyLightLimiterEffect(const LightLimiterParameterVersion2 & params, LightLimiterState & state, const bool enabled, std::span<std::span<const int32_t>> inputs, std::span<std::span<int32_t>> outputs, const uint32_t sample_count, LightLimiterStatistics * statistics)
{
    constexpr int64_t min{std::numeric_limits<int32_t>::min()};
    constexpr int64_t max{std::numeric_limits<int32_t>::max()};

    if (enabled)
    {
        if (statistics && params.statistics_reset_required)
        {
            for (uint32_t i = 0; i < params.channel_count; i++)
            {
                statistics->channel_compression_gain_min[i] = 1.0f;
                statistics->channel_max_sample[i] = 0;
            }
        }

        const Common::FixedPoint<49, 15> input_gain{params.input_gain};
        const Common::FixedPoint<49, 15> output_gain{params.output_gain};
        const Common::FixedPoint<49, 15> threshold{params.threshold};
        const Common::FixedPoint<49, 15> attack_fp{params.attack_coeff};
        const Common::FixedPoint<49, 15> release_fp{params.release_coeff};
        const Common::FixedPoint<49, 15> one_fp{1.0f};
        const Common::FixedPoint<49, 15> two_fp{2.0};
        const bool mode2 = params.processing_mode != LightLimiterProcessingMode::Mode1;
        const uint32_t lookahead_len = params.look_ahead_samples_min;
        const bool use_fast_scale = std::in_range<int32_t>(input_gain.to_raw());
        const int32_t input_gain_i32 = use_fast_scale ? static_cast<int32_t>(input_gain.to_raw()) : 0;
        static const LimiterScaleKernel scale_kernel = SelectLimiterScaleKernel();

        std::array<int64_t, LIMITER_BLOCK_SAMPLES> sample_blk{};
        std::array<int64_t, LIMITER_BLOCK_SAMPLES> abs_blk{};

        for (uint32_t channel = 0; channel < params.channel_count; channel++)
        {
            const int32_t * const in_ptr = inputs[channel].data();
            int32_t * const out_ptr = outputs[channel].data();
            auto & lookahead_buf = state.look_ahead_sample_buffers[channel];
            Common::FixedPoint<49, 15> * const lookahead_ptr = lookahead_buf.data();
            uint32_t lookahead_off = state.look_ahead_sample_offsets[channel];
            Common::FixedPoint<49, 15> avg = state.samples_average[channel];
            Common::FixedPoint<49, 15> comp_gain = state.compression_gain[channel];
            float max_sample_stat = statistics ? statistics->channel_max_sample[channel] : 0.0f;
            float min_gain_stat = statistics ? statistics->channel_compression_gain_min[channel] : 1.0f;
            int64_t max_abs_raw = 0;
            int64_t min_gain_raw = std::numeric_limits<int64_t>::max();

            for (uint32_t block_start = 0; block_start < sample_count; block_start += LIMITER_BLOCK_SAMPLES)
            {
                const uint32_t block_len = (std::min)(LIMITER_BLOCK_SAMPLES, sample_count - block_start);
                if (use_fast_scale)
                {
                    const int64_t blk_max = scale_kernel(in_ptr + block_start, sample_blk.data(),
                                                         abs_blk.data(), block_len, input_gain_i32);
                    if (blk_max > max_abs_raw)
                    {
                        max_abs_raw = blk_max;
                    }
                }
                else
                {
                    for (uint32_t i = 0; i < block_len; ++i)
                    {
                        const Common::FixedPoint<49, 15> s{
                            Common::FixedPoint<49, 15>::from_base(in_ptr[block_start + i]) * input_gain};
                        const int64_t sr = s.to_raw();
                        const int64_t ar = sr < 0 ? -sr : sr;
                        sample_blk[i] = sr;
                        abs_blk[i] = ar;
                        if (ar > max_abs_raw)
                        {
                            max_abs_raw = ar;
                        }
                    }
                }

                for (uint32_t i = 0; i < block_len; ++i)
                {
                    const Common::FixedPoint<49, 15> sample = Common::FixedPoint<49, 15>::from_base(sample_blk[i]);
                    const Common::FixedPoint<49, 15> abs_sample = Common::FixedPoint<49, 15>::from_base(abs_blk[i]);

                    const Common::FixedPoint<49, 15> env_coeff = abs_sample > avg ? attack_fp : release_fp;
                    avg += ((abs_sample - avg) * env_coeff).to_float();

                    Common::FixedPoint<49, 15> attenuation{one_fp};
                    if (avg > threshold)
                    {
                        Common::FixedPoint<49, 15> new_average_sample{ReciprocalEstimate(avg.to_double())};
                        if (mode2)
                        {
                            // Two Newton-Raphson steps
                            const Common::FixedPoint<49, 15> temp{two_fp - (avg * new_average_sample)};
                            new_average_sample = two_fp - (avg * temp);
                        }
                        attenuation = threshold * new_average_sample;
                    }

                    const Common::FixedPoint<49, 15> gain_coeff = attenuation < comp_gain ? attack_fp : release_fp;
                    comp_gain += (attenuation - comp_gain) * gain_coeff;

                    const Common::FixedPoint<49, 15> lookahead_sample{lookahead_ptr[lookahead_off]};
                    lookahead_ptr[lookahead_off] = sample;
                    ++lookahead_off;
                    if (lookahead_off >= lookahead_len)
                    {
                        lookahead_off = lookahead_off == lookahead_len ? 0 : (lookahead_off % lookahead_len);
                    }

                    // (x * one).to_long() == x.to_raw() since scaling by 2^15 clears fractional bits.
                    const int64_t out_raw = (lookahead_sample * comp_gain * output_gain).to_raw();
                    out_ptr[block_start + i] = static_cast<int32_t>(std::clamp(out_raw, min, max));

                    if (comp_gain.to_raw() < min_gain_raw)
                    {
                        min_gain_raw = comp_gain.to_raw();
                    }
                }
            }

            state.samples_average[channel] = avg;
            state.compression_gain[channel] = comp_gain;
            state.look_ahead_sample_offsets[channel] = lookahead_off;
            if (statistics && sample_count > 0)
            {
                statistics->channel_max_sample[channel] =
                    (std::max)(max_sample_stat, Common::FixedPoint<49, 15>::from_base(max_abs_raw).to_float());
                statistics->channel_compression_gain_min[channel] =
                    (std::min)(min_gain_stat, Common::FixedPoint<49, 15>::from_base(min_gain_raw).to_float());
            }
            else if (statistics)
            {
                statistics->channel_max_sample[channel] = max_sample_stat;
                statistics->channel_compression_gain_min[channel] = min_gain_stat;
            }
        }
    }
    else
    {
        for (uint32_t i = 0; i < params.channel_count; i++)
        {
            if (params.inputs[i] != params.outputs[i])
            {
                std::memcpy(outputs[i].data(), inputs[i].data(), outputs[i].size_bytes());
            }
        }
    }
}

void LightLimiterVersion1Command::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("LightLimiterVersion1Command\n\tinputs: ");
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

void LightLimiterVersion1Command::Process(const CommandListProcessor & processor)
{
    std::array<std::span<const int32_t>, MaxChannels> input_buffers{};
    std::array<std::span<int32_t>, MaxChannels> output_buffers{};

    for (uint32_t i = 0; i < parameter.channel_count; i++)
    {
        input_buffers[i] = processor.mix_buffers.subspan(inputs[i] * processor.sample_count, processor.sample_count);
        output_buffers[i] = processor.mix_buffers.subspan(outputs[i] * processor.sample_count, processor.sample_count);
    }

    LightLimiterState * state_{processor.WorkbufferAt<LightLimiterState>(state)};

    if (effect_enabled)
    {
        if (parameter.state == EffectParameterState::Updating)
        {
            UpdateLightLimiterEffectParameter(parameter, *state_);
        }
        else if (parameter.state == EffectParameterState::Initialized)
        {
            InitializeLightLimiterEffect(parameter, *state_, workbuffer);
        }
    }

    LightLimiterStatistics * statistics{nullptr};
    ApplyLightLimiterEffect(parameter, *state_, effect_enabled, input_buffers, output_buffers, processor.sample_count, statistics);
}

bool LightLimiterVersion1Command::Verify(const CommandListProcessor & processor)
{
    return true;
}

void LightLimiterVersion2Command::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("LightLimiterVersion2Command\n\tinputs: \n");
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

void LightLimiterVersion2Command::Process(const CommandListProcessor & processor)
{
    std::array<std::span<const int32_t>, MaxChannels> input_buffers{};
    std::array<std::span<int32_t>, MaxChannels> output_buffers{};

    for (uint32_t i = 0; i < parameter.channel_count; i++)
    {
        input_buffers[i] = processor.mix_buffers.subspan(inputs[i] * processor.sample_count, processor.sample_count);
        output_buffers[i] = processor.mix_buffers.subspan(outputs[i] * processor.sample_count, processor.sample_count);
    }

    LightLimiterState * state_{processor.WorkbufferAt<LightLimiterState>(state)};

    if (effect_enabled)
    {
        if (parameter.state == EffectParameterState::Updating)
        {
            UpdateLightLimiterEffectParameter(parameter, *state_);
        }
        else if (parameter.state == EffectParameterState::Initialized)
        {
            InitializeLightLimiterEffect(parameter, *state_, workbuffer);
        }
    }

    LightLimiterStatistics * statistics{processor.WorkbufferAt<LightLimiterStatistics>(result_state)};
    ApplyLightLimiterEffect(parameter, *state_, effect_enabled, input_buffers, output_buffers, processor.sample_count, statistics);
}

bool LightLimiterVersion2Command::Verify(const CommandListProcessor & processor)
{
    return true;
}
