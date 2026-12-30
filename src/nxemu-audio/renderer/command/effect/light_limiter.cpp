// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <utility>

#include "module_common/formatter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/light_limiter.h"

namespace
{
constexpr uint32_t LIMITER_BLOCK_SAMPLES = 256;

inline int64_t LimiterScale(const int32_t * in, int64_t * out_sample, int64_t * out_abs,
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
        max_abs = a > max_abs ? a : max_abs;
    }
    return max_abs;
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

        std::array<int64_t, LIMITER_BLOCK_SAMPLES> sample_blk{};
        std::array<int64_t, LIMITER_BLOCK_SAMPLES> abs_blk{};

        for (uint32_t channel = 0; channel < params.channel_count; channel++)
        {
            const int32_t * const in_ptr = inputs[channel].data();
            int32_t * const out_ptr = outputs[channel].data();
            std::vector<Common::FixedPoint<49, 15>> & lookahead_buf = state.look_ahead_sample_buffers[channel];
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
                    const int64_t blk_max = LimiterScale(in_ptr + block_start, sample_blk.data(),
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
