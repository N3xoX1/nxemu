// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include "module_common/log.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/delay.h"

namespace
{
constexpr uint32_t DELAY_BLOCK_SAMPLES = 256;

inline void ScaleDelayInput(const int32_t * in, int64_t * out_in_gained, int64_t * out_dry,
                            uint32_t count, int32_t in_gain_raw, int32_t dry_gain_raw) noexcept
{
    const int64_t ig = in_gain_raw;
    const int64_t dg = dry_gain_raw;
    for (uint32_t i = 0; i < count; ++i)
    {
        const int64_t s = static_cast<int32_t>(static_cast<uint32_t>(in[i]) << 6);
        out_in_gained[i] = s * ig;
        out_dry[i] = s * dg;
    }
}
} // namespace

static void SetDelayEffectParameter(const DelayParameterVersion1 & params, DelayState & state)
{
    Common::FixedPoint<18, 14> channel_spread{params.channel_spread};
    state.feedback_gain = params.feedback_gain * 0.97998046875f;
    state.delay_feedback_gain = state.feedback_gain * (1.0f - channel_spread);
    if (params.channel_count == 4 || params.channel_count == 6)
    {
        channel_spread >>= 1;
    }
    state.delay_feedback_cross_gain = channel_spread * state.feedback_gain;
    state.lowpass_feedback_gain = params.lowpass_amount * 0.949951171875f;
    state.lowpass_gain = 1.0f - state.lowpass_feedback_gain;
}

static void InitializeDelayEffect(const DelayParameterVersion1 & params, DelayState & state, [[maybe_unused]] const CpuAddr workbuffer)
{
    state = {};

    for (uint32_t channel = 0; channel < params.channel_count; channel++)
    {
        Common::FixedPoint<32, 32> sample_count_max{0.064f};
        sample_count_max *= params.sample_rate.to_int_floor() * params.delay_time_max;

        Common::FixedPoint<18, 14> delay_time{params.delay_time};
        delay_time *= params.sample_rate / 1000;
        Common::FixedPoint<32, 32> sample_count{delay_time};

        if (sample_count > sample_count_max)
        {
            sample_count = sample_count_max;
        }

        state.delay_lines[channel].sample_count_max = sample_count_max.to_int_floor();
        state.delay_lines[channel].sample_count = sample_count.to_int_floor();
        state.delay_lines[channel].buffer.resize(state.delay_lines[channel].sample_count, 0);
        if (state.delay_lines[channel].sample_count == 0)
        {
            state.delay_lines[channel].buffer.push_back(0);
        }
        state.delay_lines[channel].buffer_pos = 0;
        state.delay_lines[channel].decay_rate = 1.0f;
    }

    SetDelayEffectParameter(params, state);
}

template <uint32_t NumChannels>
static void ApplyDelay(const DelayParameterVersion1 & params, DelayState & state, std::span<std::span<const int32_t>> inputs, std::span<std::span<int32_t>> outputs, const uint32_t sample_count)
{
    const Common::FixedPoint<18, 14> in_gain{params.in_gain};
    const Common::FixedPoint<18, 14> dry_gain{params.dry_gain};
    const Common::FixedPoint<18, 14> wet_gain{params.wet_gain};
    const Common::FixedPoint<18, 14> feedback_gain{state.feedback_gain};
    const Common::FixedPoint<18, 14> delay_fb_gain{state.delay_feedback_gain};
    const Common::FixedPoint<18, 14> delay_cross_gain{state.delay_feedback_cross_gain};
    const Common::FixedPoint<18, 14> lp_gain{state.lowpass_gain};
    const Common::FixedPoint<18, 14> lp_fb_gain{state.lowpass_feedback_gain};
    const Common::FixedPoint<18, 14> lfe_fb_gain{params.feedback_gain};

    const int32_t in_gain_raw = in_gain.to_raw();
    const int32_t dry_gain_raw = dry_gain.to_raw();

    std::array<const int32_t *, NumChannels> in_ptrs{};
    std::array<int32_t *, NumChannels> out_ptrs{};
    std::array<Common::FixedPoint<50, 14> *, NumChannels> buf_ptrs{};
    std::array<uint32_t, NumChannels> buf_lens{};
    std::array<uint32_t, NumChannels> buf_pos{};
    std::array<Common::FixedPoint<50, 14>, NumChannels> lp_z{};
    for (uint32_t ch = 0; ch < NumChannels; ++ch)
    {
        in_ptrs[ch] = inputs[ch].data();
        out_ptrs[ch] = outputs[ch].data();
        buf_ptrs[ch] = state.delay_lines[ch].buffer.data();
        buf_lens[ch] = static_cast<uint32_t>(state.delay_lines[ch].buffer.size());
        buf_pos[ch] = state.delay_lines[ch].buffer_pos;
        lp_z[ch] = state.lowpass_z[ch];
    }

    std::array<std::array<int64_t, DELAY_BLOCK_SAMPLES>, NumChannels> in_gained_blk{};
    std::array<std::array<int64_t, DELAY_BLOCK_SAMPLES>, NumChannels> dry_blk{};

    for (uint32_t block_start = 0; block_start < sample_count; block_start += DELAY_BLOCK_SAMPLES)
    {
        const uint32_t block_len = (std::min)(DELAY_BLOCK_SAMPLES, sample_count - block_start);
        for (uint32_t ch = 0; ch < NumChannels; ++ch)
        {
            ScaleDelayInput(in_ptrs[ch] + block_start, in_gained_blk[ch].data(), dry_blk[ch].data(),
                            block_len, in_gain_raw, dry_gain_raw);
        }

        for (uint32_t i = 0; i < block_len; ++i)
        {
            std::array<Common::FixedPoint<50, 14>, NumChannels> delay_samples{};
            for (uint32_t ch = 0; ch < NumChannels; ++ch)
            {
                delay_samples[ch] = buf_ptrs[ch][buf_pos[ch]];
            }

            // Sparse feedback matrix multiplication (hoisted & zero-elided)
            std::array<Common::FixedPoint<50, 14>, NumChannels> gained_samples{};
            if constexpr (NumChannels == 1)
            {
                gained_samples[0] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[0][i]) +
                                    delay_samples[0] * feedback_gain;
            }
            else if constexpr (NumChannels == 2)
            {
                gained_samples[0] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[0][i]) +
                                    delay_samples[0] * delay_fb_gain + delay_samples[1] * delay_cross_gain;
                gained_samples[1] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[1][i]) +
                                    delay_samples[0] * delay_cross_gain + delay_samples[1] * delay_fb_gain;
            }
            else if constexpr (NumChannels == 4)
            {
                gained_samples[0] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[0][i]) +
                                    delay_samples[0] * delay_fb_gain +
                                    delay_samples[1] * delay_cross_gain +
                                    delay_samples[2] * delay_cross_gain;
                gained_samples[1] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[1][i]) +
                                    delay_samples[0] * delay_cross_gain +
                                    delay_samples[1] * delay_fb_gain +
                                    delay_samples[3] * delay_cross_gain;
                gained_samples[2] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[2][i]) +
                                    delay_samples[0] * delay_cross_gain +
                                    delay_samples[2] * delay_fb_gain +
                                    delay_samples[3] * delay_cross_gain;
                gained_samples[3] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[3][i]) +
                                    delay_samples[1] * delay_cross_gain +
                                    delay_samples[2] * delay_cross_gain +
                                    delay_samples[3] * delay_fb_gain;
            }
            else if constexpr (NumChannels == 6)
            {
                gained_samples[0] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[0][i]) +
                                    delay_samples[0] * delay_fb_gain +
                                    delay_samples[2] * delay_cross_gain +
                                    delay_samples[4] * delay_cross_gain;
                gained_samples[1] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[1][i]) +
                                    delay_samples[1] * delay_fb_gain +
                                    delay_samples[2] * delay_cross_gain +
                                    delay_samples[5] * delay_cross_gain;
                gained_samples[2] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[2][i]) +
                                    delay_samples[0] * delay_cross_gain +
                                    delay_samples[1] * delay_cross_gain +
                                    delay_samples[2] * delay_fb_gain;
                gained_samples[3] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[3][i]) +
                                    delay_samples[3] * lfe_fb_gain;
                gained_samples[4] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[4][i]) +
                                    delay_samples[0] * delay_cross_gain +
                                    delay_samples[4] * delay_fb_gain +
                                    delay_samples[5] * delay_cross_gain;
                gained_samples[5] = Common::FixedPoint<50, 14>::from_base(in_gained_blk[5][i]) +
                                    delay_samples[1] * delay_cross_gain +
                                    delay_samples[4] * delay_cross_gain +
                                    delay_samples[5] * delay_fb_gain;
            }

            const uint32_t sample_index = block_start + i;
            for (uint32_t ch = 0; ch < NumChannels; ++ch)
            {
                lp_z[ch] = gained_samples[ch] * lp_gain + lp_z[ch] * lp_fb_gain;
                buf_ptrs[ch][buf_pos[ch]] = lp_z[ch];
                const uint32_t next_pos = buf_pos[ch] + 1;
                buf_pos[ch] = next_pos < buf_lens[ch] ? next_pos : 0;
                const Common::FixedPoint<50, 14> mixed =
                    Common::FixedPoint<50, 14>::from_base(dry_blk[ch][i]) + delay_samples[ch] * wet_gain;
                out_ptrs[ch][sample_index] = mixed.to_int_floor() / 64;
            }
        }
    }

    for (uint32_t ch = 0; ch < NumChannels; ++ch)
    {
        state.delay_lines[ch].buffer_pos = buf_pos[ch];
        state.lowpass_z[ch] = lp_z[ch];
    }
}

static void ApplyDelayEffect(const DelayParameterVersion1 & params, DelayState & state, const bool enabled, std::span<std::span<const int32_t>> inputs, std::span<std::span<int32_t>> outputs, const uint32_t sample_count)
{

    if (!IsChannelCountValid(params.channel_count))
    {
        LOG_ERROR(Service_Audio, "Invalid delay channels {}", params.channel_count);
        return;
    }

    if (enabled)
    {
        switch (params.channel_count)
        {
        case 1:
            ApplyDelay<1>(params, state, inputs, outputs, sample_count);
            break;
        case 2:
            ApplyDelay<2>(params, state, inputs, outputs, sample_count);
            break;
        case 4:
            ApplyDelay<4>(params, state, inputs, outputs, sample_count);
            break;
        case 6:
            ApplyDelay<6>(params, state, inputs, outputs, sample_count);
            break;
        default:
            for (uint32_t channel = 0; channel < params.channel_count; channel++)
            {
                if (inputs[channel].data() != outputs[channel].data())
                {
                    std::memcpy(outputs[channel].data(), inputs[channel].data(), sample_count * sizeof(int32_t));
                }
            }
            break;
        }
    }
    else
    {
        for (uint32_t channel = 0; channel < params.channel_count; channel++)
        {
            if (inputs[channel].data() != outputs[channel].data())
            {
                std::memcpy(outputs[channel].data(), inputs[channel].data(), sample_count * sizeof(int32_t));
            }
        }
    }
}

void DelayCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("DelayCommand\n\tenabled {} \n\tinputs: ", effect_enabled);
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

void DelayCommand::Process(const CommandListProcessor & processor)
{
    std::array<std::span<const int32_t>, MaxChannels> input_buffers{};
    std::array<std::span<int32_t>, MaxChannels> output_buffers{};

    for (int16_t i = 0; i < parameter.channel_count; i++)
    {
        input_buffers[i] = processor.mix_buffers.subspan(inputs[i] * processor.sample_count, processor.sample_count);
        output_buffers[i] = processor.mix_buffers.subspan(outputs[i] * processor.sample_count, processor.sample_count);
    }

    DelayState * state_{processor.WorkbufferAt<DelayState>(state)};

    if (effect_enabled)
    {
        if (parameter.state == EffectParameterState::Updating)
        {
            SetDelayEffectParameter(parameter, *state_);
        }
        else if (parameter.state == EffectParameterState::Initialized)
        {
            InitializeDelayEffect(parameter, *state_, workbuffer);
        }
    }
    ApplyDelayEffect(parameter, *state_, effect_enabled, input_buffers, output_buffers, processor.sample_count);
}

bool DelayCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
