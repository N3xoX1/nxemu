// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include <cstring>
#include <span>
#include <vector>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/compressor.h"
#include "yuzu_common/logging/formatter.h"

constexpr float KneeWidth = 3.0f;
// Mix buffers hold samples at 16-bit scale.
constexpr float SampleScale = 32768.0f;
constexpr float SilenceLevel = -100.0f;

static float DecibelToLinear(float decibels)
{
    return std::pow(10.0f, decibels / 20.0f);
}

static void SetCompressorEffectParameter(const CompressorParameterVersion2 & params, CompressorState & state)
{
    const float ratio{1.0f / params.compressor_ratio};
    const float makeup_gain{params.makeup_gain_enabled ? params.threshold * 0.5f * (ratio - 1.0f) - 3.0f : 0.0f};
    state.makeup_gain = makeup_gain;
    state.gain_coefficient = params.attack_coefficient;
    state.knee_factor = (1.0f - ratio) / (2.0f * KneeWidth);
    state.knee_start = params.threshold - KneeWidth / 2.0f;
    state.knee_end = params.threshold + KneeWidth / 2.0f;
    state.output_gain = DecibelToLinear(params.out_gain + makeup_gain);
}

static void InitializeCompressorEffect(const CompressorParameterVersion2 & params, CompressorState & state)
{
    state = {};
    state.input_mean_square = 0.0f;
    state.gain_target = 1.0f;
    state.gain = 1.0f;
    SetCompressorEffectParameter(params, state);
}

static float CompressorGainTarget(const CompressorParameterVersion2 & params, const CompressorState & state, float mean_square)
{
    const float level{mean_square < 1.0e-10f ? SilenceLevel : std::log10(mean_square) * 10.0f};
    if (level < state.knee_start)
    {
        return 1.0f;
    }
    if (level >= state.knee_end)
    {
        return DecibelToLinear((1.0f / params.compressor_ratio - 1.0f) * (level - params.threshold));
    }
    return DecibelToLinear((level - state.knee_start) * (level - state.knee_start) * -state.knee_factor);
}

static void ApplyCompressorEffect(const CompressorParameterVersion2 & params, CompressorState & state, bool enabled, std::span<std::span<const int32_t>> input_buffers, std::span<std::span<int32_t>> output_buffers, uint32_t sample_count)
{
    if (!enabled)
    {
        for (int16_t channel = 0; channel < params.channel_count; channel++)
        {
            if (params.inputs[channel] != params.outputs[channel])
            {
                std::memcpy(output_buffers[channel].data(), input_buffers[channel].data(), output_buffers[channel].size_bytes());
            }
        }
        return;
    }

    float input_mean_square{state.input_mean_square};
    float gain_target{state.gain_target};
    float gain{state.gain};
    float gain_coefficient{state.gain_coefficient};

    for (uint32_t i = 0; i < sample_count; i++)
    {
        float mean_square{0.0f};
        for (int16_t channel = 0; channel < params.channel_count; channel++)
        {
            const float sample{static_cast<float>(input_buffers[channel][i]) / SampleScale};
            mean_square += sample * sample;
        }
        input_mean_square += params.input_coefficient * (mean_square / params.channel_count - input_mean_square);

        const float target{CompressorGainTarget(params, state, input_mean_square)};
        float next_gain_target{target};
        float coefficient{params.attack_coefficient};
        if (gain_target - target <= 0.08f)
        {
            coefficient = params.release_coefficient;
            if (gain_target - target >= -0.08f)
            {
                if (std::abs(gain - target) >= 0.001f)
                {
                    next_gain_target = gain_target;
                }
                coefficient = gain_coefficient;
            }
        }
        gain += coefficient * (target - gain);

        for (int16_t channel = 0; channel < params.channel_count; channel++)
        {
            output_buffers[channel][i] = static_cast<int32_t>(static_cast<float>(input_buffers[channel][i]) * gain * state.output_gain);
        }
        gain_target = next_gain_target;
        gain_coefficient = coefficient;
    }

    state.input_mean_square = input_mean_square;
    state.gain_target = gain_target;
    state.gain = gain;
    state.gain_coefficient = gain_coefficient;
}

void CompressorCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("CompressorCommand\n\tenabled {} \n\tinputs: ", effect_enabled);
    for (int16_t i = 0; i < parameter.channel_count; i++)
    {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n\toutputs: ";
    for (int16_t i = 0; i < parameter.channel_count; i++)
    {
        string += fmt::format("{:02X}, ", outputs[i]);
    }
    string += "\n";
}

void CompressorCommand::Process(const CommandListProcessor & processor)
{
    std::array<std::span<const int32_t>, MaxChannels> input_buffers{};
    std::array<std::span<int32_t>, MaxChannels> output_buffers{};

    for (int16_t i = 0; i < parameter.channel_count; i++)
    {
        input_buffers[i] = processor.mix_buffers.subspan(inputs[i] * processor.sample_count, processor.sample_count);
        output_buffers[i] = processor.mix_buffers.subspan(outputs[i] * processor.sample_count, processor.sample_count);
    }

    CompressorState * state_{processor.WorkbufferAt<CompressorState>(state)};

    if (effect_enabled)
    {
        if (parameter.state == EffectParameterState::Updating)
        {
            SetCompressorEffectParameter(parameter, *state_);
        }
        else if (parameter.state == EffectParameterState::Initialized)
        {
            InitializeCompressorEffect(parameter, *state_);
        }
    }

    ApplyCompressorEffect(parameter, *state_, effect_enabled, input_buffers, output_buffers, processor.sample_count);
}

bool CompressorCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
