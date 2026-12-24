// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/light_limiter.h"
#include "yuzu_common/logging/formatter.h"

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

        for (uint32_t sample_index = 0; sample_index < sample_count; sample_index++)
        {
            for (uint32_t channel = 0; channel < params.channel_count; channel++)
            {
                Common::FixedPoint<49, 15> sample{(Common::FixedPoint<49, 15>(inputs[channel][sample_index]) / Common::FixedPoint<49, 15>::one) * params.input_gain};
                Common::FixedPoint<49, 15> abs_sample{sample};
                if (sample < 0.0f)
                {
                    abs_sample = -sample;
                }
                float coeff{abs_sample > state.samples_average[channel] ? params.attack_coeff : params.release_coeff};
                state.samples_average[channel] += ((abs_sample - state.samples_average[channel]) * coeff).to_float();

                Common::FixedPoint<49, 15> new_average_sample{Common::FixedPoint<49, 15>(ReciprocalEstimate(state.samples_average[channel].to_double()))};
                if (params.processing_mode != LightLimiterProcessingMode::Mode1)
                {
                    // Two Newton-Raphson steps
                    Common::FixedPoint<49, 15> temp{2.0 - (state.samples_average[channel] * new_average_sample)};
                    new_average_sample = 2.0 - (state.samples_average[channel] * temp);
                }

                bool above_threshold{state.samples_average[channel] > params.threshold};
                Common::FixedPoint<49, 15> attenuation{above_threshold ? params.threshold * new_average_sample : 1.0f};
                coeff = attenuation < state.compression_gain[channel] ? params.attack_coeff : params.release_coeff;
                state.compression_gain[channel] += (attenuation - state.compression_gain[channel]) * coeff;

                Common::FixedPoint<49, 15> lookahead_sample{state.look_ahead_sample_buffers[channel][state.look_ahead_sample_offsets[channel]]};

                state.look_ahead_sample_buffers[channel][state.look_ahead_sample_offsets[channel]] = sample;
                state.look_ahead_sample_offsets[channel] = (state.look_ahead_sample_offsets[channel] + 1) % params.look_ahead_samples_min;

                outputs[channel][sample_index] = static_cast<int32_t>(std::clamp((lookahead_sample * state.compression_gain[channel] * params.output_gain * Common::FixedPoint<49, 15>::one).to_long(), min, max));

                if (statistics)
                {
                    statistics->channel_max_sample[channel] = std::max(statistics->channel_max_sample[channel], abs_sample.to_float());
                    statistics->channel_compression_gain_min[channel] = std::min(statistics->channel_compression_gain_min[channel], state.compression_gain[channel].to_float());
                }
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
