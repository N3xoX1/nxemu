// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "module_common/formatter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/light_limiter.h"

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
                const float sample{static_cast<float>(inputs[channel][sample_index]) / 32768.0f * params.input_gain};
                const float abs_sample{std::abs(sample)};

                float & average{state.samples_average[channel]};
                average += (abs_sample - average) * (abs_sample > average ? params.attack_coeff : params.release_coeff);

                const float attenuation{average > params.threshold ? params.threshold / average : 1.0f};
                float & gain{state.compression_gain[channel]};
                gain += (attenuation - gain) * (attenuation < gain ? params.attack_coeff : params.release_coeff);

                int32_t & offset{state.look_ahead_sample_offsets[channel]};
                const float lookahead_sample{state.look_ahead_sample_buffers[channel][offset]};
                state.look_ahead_sample_buffers[channel][offset] = sample;
                offset = (offset + 1) % params.look_ahead_samples_min;

                outputs[channel][sample_index] = static_cast<int32_t>(std::clamp(static_cast<int64_t>(lookahead_sample * gain * params.output_gain * 32768.0f), min, max));

                if (statistics)
                {
                    statistics->channel_max_sample[channel] = std::max(statistics->channel_max_sample[channel], abs_sample);
                    statistics->channel_compression_gain_min[channel] = std::min(statistics->channel_compression_gain_min[channel], gain);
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
