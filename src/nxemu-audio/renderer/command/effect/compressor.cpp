// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include <cstring>
#include <span>
#include <vector>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/compressor.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/logging/formatter.h"

static void SetCompressorEffectParameter(const CompressorParameterVersion2 & params, CompressorState & state)
{
    const float ratio{1.0f / params.compressor_ratio};
    float makeup_gain{0.0f};
    if (params.makeup_gain_enabled)
    {
        makeup_gain = (params.threshold * 0.5f) * (ratio - 1.0f) - 3.0f;
    }
    state.makeup_gain = makeup_gain;
    state.unk_18 = params.unk_28;

    const float a{(params.out_gain + makeup_gain) / 20.0f * 3.3219f};
    const float b{(a - std::trunc(a)) * 0.69315f};
    const float c{std::pow(2.0f, b)};

    state.unk_0C = (1.0f - ratio) / 6.0f;
    state.unk_14 = params.threshold + 1.5f;
    state.unk_10 = params.threshold - 1.5f;
    state.unk_20 = c;
}

static void InitializeCompressorEffect(const CompressorParameterVersion2 & params, CompressorState & state)
{
    state = {};

    state.unk_00 = 0;
    state.unk_04 = 1.0f;
    state.unk_08 = 1.0f;

    SetCompressorEffectParameter(params, state);
}

static void ApplyCompressorEffect(const CompressorParameterVersion2 & params, CompressorState & state, bool enabled, std::span<std::span<const int32_t>> input_buffers, std::span<std::span<int32_t>> output_buffers, uint32_t sample_count)
{
    if (enabled)
    {
        float state_00{state.unk_00};
        float state_04{state.unk_04};
        float state_08{state.unk_08};
        float state_18{state.unk_18};

        for (uint32_t i = 0; i < sample_count; i++)
        {
            float a{0.0f};
            for (int16_t channel = 0; channel < params.channel_count; channel++)
            {
                const Common::FixedPoint<49, 15> input_sample{Common::FixedPoint<49, 15>(input_buffers[channel][i])};
                a += (input_sample * input_sample).to_float();
            }

            state_00 += params.unk_24 * ((a / params.channel_count) - state.unk_00);

            float b{-100.0f};
            float c{0.0f};
            if (state_00 >= 1.0e-10)
            {
                b = std::log10(state_00) * 10.0f;
                c = 1.0f;
            }

            if (b >= state.unk_10)
            {
                const float d{b >= state.unk_14 ? ((1.0f / params.compressor_ratio) - 1.0f) * (b - params.threshold) : (b - state.unk_10) * (b - state.unk_10) * -state.unk_0C};
                const float e{d / 20.0f * 3.3219f};
                const float f{(e - std::trunc(e)) * 0.69315f};
                c = std::pow(2.0f, f);
            }

            state_18 = params.unk_28;
            float tmp{c};
            if ((state_04 - c) <= 0.08f)
            {
                state_18 = params.unk_2C;
                if (((state_04 - c) >= -0.08f) && (std::abs(state_08 - c) >= 0.001f))
                {
                    tmp = state_04;
                }
            }

            state_04 = tmp;
            state_08 += (c - state_08) * state_18;

            for (int16_t channel = 0; channel < params.channel_count; channel++)
            {
                output_buffers[channel][i] = static_cast<int32_t>(static_cast<float>(input_buffers[channel][i]) * state_08 * state.unk_20);
            }
        }

        state.unk_00 = state_00;
        state.unk_04 = state_04;
        state.unk_08 = state_08;
        state.unk_18 = state_18;
    }
    else
    {
        for (int16_t channel = 0; channel < params.channel_count; channel++)
        {
            if (params.inputs[channel] != params.outputs[channel])
            {
                std::memcpy(output_buffers[channel].data(), input_buffers[channel].data(), output_buffers[channel].size_bytes());
            }
        }
    }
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
