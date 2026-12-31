// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <numbers>
#include <ranges>

#include "common/polyfill_ranges.h"
#include "module_common/formatter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/reverb.h"

namespace
{
constexpr uint32_t REVERB_BLOCK_SAMPLES = 256;

inline void ReverbDry(const int32_t * in, int64_t * out_dry, uint32_t count,
                      int32_t dry_gain_raw) noexcept
{
    const int64_t dg = dry_gain_raw;
    for (uint32_t i = 0; i < count; ++i)
    {
        out_dry[i] = static_cast<int64_t>(in[i]) * dg;
    }
}

inline void ReverbSum2(const int32_t * a, const int32_t * b, int64_t * out,
                       uint32_t count) noexcept
{
    for (uint32_t i = 0; i < count; ++i)
    {
        out[i] = static_cast<int64_t>(a[i]) + static_cast<int64_t>(b[i]);
    }
}

inline void ReverbAcc2(const int32_t * a, const int32_t * b, int64_t * acc,
                       uint32_t count) noexcept
{
    for (uint32_t i = 0; i < count; ++i)
    {
        acc[i] += static_cast<int64_t>(a[i]) + static_cast<int64_t>(b[i]);
    }
}
} // namespace

constexpr std::array<float, ReverbState::MaxDelayLines> FdnMaxDelayLineTimes = {
    53.9532470703125f,
    79.19256591796875f,
    116.23876953125f,
    170.61529541015625f,
};

constexpr std::array<float, ReverbState::MaxDelayLines> DecayMaxDelayLineTimes = {
    7.0f,
    9.0f,
    13.0f,
    17.0f,
};

constexpr std::array<std::array<float, ReverbState::MaxDelayTaps + 1>, ReverbState::NumEarlyModes> EarlyDelayTimes = {{
    {0.000000f, 3.500000f, 2.799988f, 3.899963f, 2.699951f, 13.399963f, 7.899963f, 8.399963f, 9.899963f, 12.000000f, 12.500000f},
    {0.000000f, 11.799988f, 5.500000f, 11.199951f, 10.399963f, 38.099976f, 22.199951f, 29.599976f, 21.199951f, 24.799988f, 40.000000f},
    {0.000000f, 41.500000f, 20.500000f, 41.299988f, 0.000000f, 29.500000f, 33.799988f, 45.199951f, 46.799988f, 0.000000f, 50.000000f},
    {33.099976f, 43.299988f, 22.799988f, 37.899963f, 14.899963f, 35.299988f, 17.899963f, 34.199951f, 0.000000f, 43.299988f, 50.000000f},
    {0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f},
}};

constexpr std::array<std::array<float, ReverbState::MaxDelayTaps>, ReverbState::NumEarlyModes> EarlyDelayGains = {{
    {0.699951f, 0.679993f, 0.699951f, 0.679993f, 0.699951f, 0.679993f, 0.699951f, 0.679993f, 0.679993f, 0.679993f},
    {0.699951f, 0.679993f, 0.699951f, 0.679993f, 0.699951f, 0.679993f, 0.679993f, 0.679993f, 0.679993f, 0.679993f},
    {0.500000f, 0.699951f, 0.699951f, 0.679993f, 0.500000f, 0.679993f, 0.679993f, 0.699951f, 0.679993f, 0.000000f},
    {0.929993f, 0.919983f, 0.869995f, 0.859985f, 0.939941f, 0.809998f, 0.799988f, 0.769958f, 0.759949f, 0.649963f},
    {0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f, 0.000000f},
}};

constexpr std::array<std::array<float, ReverbState::MaxDelayLines>, ReverbState::NumLateModes> FdnDelayTimes = {{
    {53.953247f, 79.192566f, 116.238770f, 130.615295f},
    {53.953247f, 79.192566f, 116.238770f, 170.615295f},
    {5.000000f, 10.000000f, 5.000000f, 10.000000f},
    {47.029968f, 71.000000f, 103.000000f, 170.000000f},
    {53.953247f, 79.192566f, 116.238770f, 170.615295f},
}};

constexpr std::array<std::array<float, ReverbState::MaxDelayLines>, ReverbState::NumLateModes> DecayDelayTimes = {{
    {7.000000f, 9.000000f, 13.000000f, 17.000000f},
    {7.000000f, 9.000000f, 13.000000f, 17.000000f},
    {1.000000f, 1.000000f, 1.000000f, 1.000000f},
    {7.000000f, 7.000000f, 13.000000f, 9.000000f},
    {7.000000f, 9.000000f, 13.000000f, 17.000000f},
}};

static float Pow10(float val)
{
    return (val >= 0.0f) ? 1.0f : (val <= -5.3f) ? 0.0f
                                                 : std::pow(10.0f, val);
}

static float CosDegrees(float degrees)
{
    return std::cos(degrees * std::numbers::pi_v<float> / 180.0f);
}

static void UpdateReverbEffectParameter(const ReverbParameterVersion2 & params, ReverbState & state)
{
    static bool unk_initialized{false};
    static Common::FixedPoint<50, 14> unk_value{};

    const Common::FixedPoint<50, 14> sample_rate{Common::FixedPoint<50, 14>::from_base(params.sample_rate)};
    const Common::FixedPoint<50, 14> pre_delay_time{Common::FixedPoint<50, 14>::from_base(params.pre_delay)};

    for (uint32_t i = 0; i < ReverbState::MaxDelayTaps; i++)
    {
        int32_t early_delay{((pre_delay_time + EarlyDelayTimes[params.early_mode][i]) * sample_rate).to_int()};
        early_delay = std::min(early_delay, state.pre_delay_line.sample_count_max);
        state.early_delay_times[i] = early_delay + 1;
        state.early_gains[i] = Common::FixedPoint<50, 14>::from_base(params.early_gain) * EarlyDelayGains[params.early_mode][i];
    }

    if (params.channel_count == 2)
    {
        state.early_gains[4] *= 0.5f;
        state.early_gains[5] *= 0.5f;
    }

    int32_t pre_time{((pre_delay_time + EarlyDelayTimes[params.early_mode][10]) * sample_rate).to_int()};
    state.pre_delay_time = std::min(pre_time, state.pre_delay_line.sample_count_max);

    if (!unk_initialized)
    {
        unk_value = CosDegrees((1280.0f / sample_rate).to_float());
        unk_initialized = true;
    }

    for (uint32_t i = 0; i < ReverbState::MaxDelayLines; i++)
    {
        const int32_t fdn_delay{(FdnDelayTimes[params.late_mode][i] * sample_rate).to_int()};
        state.fdn_delay_lines[i].SetDelay(std::min(fdn_delay, state.fdn_delay_lines[i].sample_count_max));

        const int32_t decay_delay{(DecayDelayTimes[params.late_mode][i] * sample_rate).to_int()};
        state.decay_delay_lines[i].SetDelay(std::min(decay_delay, state.decay_delay_lines[i].sample_count_max));

        state.decay_delay_lines[i].decay = 0.5999755859375f * (1.0f - Common::FixedPoint<50, 14>::from_base(params.colouration));

        Common::FixedPoint<50, 14> a{(Common::FixedPoint<50, 14>(state.fdn_delay_lines[i].sample_count_max) + state.decay_delay_lines[i].sample_count_max) * -3};
        Common::FixedPoint<50, 14> b{a / (Common::FixedPoint<50, 14>::from_base(params.decay_time) * sample_rate)};
        Common::FixedPoint<50, 14> c{0.0f};
        Common::FixedPoint<50, 14> d{0.0f};
        Common::FixedPoint<50, 14> hf_decay_ratio{Common::FixedPoint<50, 14>::from_base(params.high_freq_decay_ratio)};

        if (hf_decay_ratio > 0.99493408203125f)
        {
            c = 0.0f;
            d = 1.0f;
        }
        else
        {
            const float e{Pow10(((((1.0f / hf_decay_ratio) - 1.0f) * 2) / 100 * (b / 10)).to_float())};
            const float f{1.0f - e};
            const Common::FixedPoint<50, 14> g{2.0f - (unk_value * e * 2)};
            const float h{std::sqrt(std::pow(g.to_float(), 2.0f) - (std::pow(f, 2.0f) * 4))};

            c = (g - h) / (f * 2.0f);
            d = 1.0f - c;
        }

        state.hf_decay_prev_gain[i] = c;
        state.hf_decay_gain[i] = Pow10((b / 1000).to_float()) * d * 0.70709228515625f;
        state.prev_feedback_output[i] = 0;
    }
}

static void InitializeReverbEffect(const ReverbParameterVersion2 & params, ReverbState & state, const CpuAddr workbuffer, const bool long_size_pre_delay_supported)
{
    state = {};

    Common::FixedPoint<50, 14> delay{Common::FixedPoint<50, 14>::from_base(params.sample_rate)};

    for (uint32_t i = 0; i < ReverbState::MaxDelayLines; i++)
    {
        uint32_t fdn_delay_time{(FdnMaxDelayLineTimes[i] * delay).to_uint_floor()};
        state.fdn_delay_lines[i].Initialize(fdn_delay_time, 1.0f);

        uint32_t decay_delay_time{(DecayMaxDelayLineTimes[i] * delay).to_uint_floor()};
        state.decay_delay_lines[i].Initialize(decay_delay_time, 0.0f);
    }

    const float pre_delay{long_size_pre_delay_supported ? 350.0f : 150.0f};
    const uint32_t pre_delay_line{(pre_delay * delay).to_uint_floor()};
    state.pre_delay_line.Initialize(pre_delay_line, 1.0f);

    const uint32_t center_delay_time{(5 * delay).to_uint_floor()};
    state.center_delay_line.Initialize(center_delay_time, 1.0f);

    UpdateReverbEffectParameter(params, state);

    for (uint32_t i = 0; i < ReverbState::MaxDelayLines; i++)
    {
        std::ranges::fill(state.fdn_delay_lines[i].buffer, 0);
        std::ranges::fill(state.decay_delay_lines[i].buffer, 0);
    }
    std::ranges::fill(state.center_delay_line.buffer, 0);
    std::ranges::fill(state.pre_delay_line.buffer, 0);
}

static void ApplyReverbEffectBypass(std::span<std::span<const int32_t>> inputs, std::span<std::span<int32_t>> outputs, const uint32_t channel_count, const uint32_t sample_count)
{
    for (uint32_t i = 0; i < channel_count; i++)
    {
        if (inputs[i].data() != outputs[i].data())
        {
            std::memcpy(outputs[i].data(), inputs[i].data(), outputs[i].size_bytes());
        }
    }
}

static Common::FixedPoint<50, 14> Axfx2AllPassTick(ReverbDelayLine & decay, ReverbDelayLine & fdn, const Common::FixedPoint<50, 14> mix)
{
    const Common::FixedPoint<50, 14> val{decay.Read()};
    const Common::FixedPoint<50, 14> mixed{mix - (val * decay.decay)};
    const Common::FixedPoint<50, 14> out{decay.Tick(mixed) + (mixed * decay.decay)};

    fdn.Tick(out);
    return out;
}

template <uint32_t NumChannels>
static void ApplyReverbEffect(const ReverbParameterVersion2 & params, ReverbState & state, std::span<std::span<const int32_t>> inputs, std::span<std::span<int32_t>> outputs, const uint32_t sample_count)
{
    static constexpr std::array<uint8_t, ReverbState::MaxDelayTaps> OutTapIndexes1Ch{
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    };
    static constexpr std::array<uint8_t, ReverbState::MaxDelayTaps> OutTapIndexes2Ch{
        0,
        0,
        1,
        1,
        0,
        1,
        0,
        0,
        1,
        1,
    };
    static constexpr std::array<uint8_t, ReverbState::MaxDelayTaps> OutTapIndexes4Ch{
        0,
        0,
        1,
        1,
        0,
        1,
        2,
        2,
        3,
        3,
    };
    static constexpr std::array<uint8_t, ReverbState::MaxDelayTaps> OutTapIndexes6Ch{
        0,
        0,
        1,
        1,
        2,
        2,
        4,
        4,
        5,
        5,
    };

    std::span<const uint8_t> tap_indexes{};
    if constexpr (NumChannels == 1)
    {
        tap_indexes = OutTapIndexes1Ch;
    }
    else if constexpr (NumChannels == 2)
    {
        tap_indexes = OutTapIndexes2Ch;
    }
    else if constexpr (NumChannels == 4)
    {
        tap_indexes = OutTapIndexes4Ch;
    }
    else if constexpr (NumChannels == 6)
    {
        tap_indexes = OutTapIndexes6Ch;
    }

    const Common::FixedPoint<50, 14> base_gain{Common::FixedPoint<50, 14>::from_base(params.base_gain)};
    const Common::FixedPoint<50, 14> late_gain{Common::FixedPoint<50, 14>::from_base(params.late_gain)};
    const Common::FixedPoint<50, 14> wet_gain{Common::FixedPoint<50, 14>::from_base(params.wet_gain)};
    const Common::FixedPoint<50, 14> lfe_scale{0.2f};
    const Common::FixedPoint<50, 14> center_scale{0.5f};
    const int32_t dry_gain_raw = params.dry_gain;

    std::array<const int32_t *, NumChannels> in_ptrs{};
    std::array<int32_t *, NumChannels> out_ptrs{};
    for (uint32_t ch = 0; ch < NumChannels; ++ch)
    {
        in_ptrs[ch] = inputs[ch].data();
        out_ptrs[ch] = outputs[ch].data();
    }

    const std::array<Common::FixedPoint<50, 14>, ReverbState::MaxDelayTaps> early_gains = state.early_gains;
    const std::array<Common::FixedPoint<50, 14>, ReverbState::MaxDelayLines> hf_prev_gain = state.hf_decay_prev_gain;
    const std::array<Common::FixedPoint<50, 14>, ReverbState::MaxDelayLines> hf_gain = state.hf_decay_gain;
    std::array<Common::FixedPoint<50, 14>, ReverbState::MaxDelayLines> prev_fb = state.prev_feedback_output;

    // Fast lockstep tap pointers when pre_delay_line wraps cleanly over its full ring
    // (sample_count == sample_count_max > 0 and all tap offsets <= sample_count).
    ReverbDelayLine & pre_line = state.pre_delay_line;
    Common::FixedPoint<50, 14> * const pre_base = pre_line.buffer.data();
    Common::FixedPoint<50, 14> * const pre_end = pre_line.buffer_end;
    bool fast_taps = pre_line.sample_count > 0 && pre_line.sample_count == pre_line.sample_count_max &&
                     pre_end == pre_base + pre_line.sample_count &&
                     state.pre_delay_time >= 0 && state.pre_delay_time <= pre_line.sample_count;
    if (fast_taps)
    {
        for (uint32_t t = 0; t < ReverbState::MaxDelayTaps; ++t)
        {
            if (state.early_delay_times[t] < 0 || state.early_delay_times[t] > pre_line.sample_count)
            {
                fast_taps = false;
                break;
            }
        }
    }

    const auto init_tap_ptr = [&](int32_t index) -> Common::FixedPoint<50, 14> * {
        Common::FixedPoint<50, 14> * p = pre_line.input - index;
        if (p < pre_base)
        {
            p += pre_line.sample_count;
        }
        if (p >= pre_end)
        {
            p = pre_base + ((p - pre_base) % (pre_line.sample_count_max + 1));
        }
        return p;
    };

    std::array<Common::FixedPoint<50, 14> *, ReverbState::MaxDelayTaps> early_tap_ptrs{};
    Common::FixedPoint<50, 14> * late_tap_ptr{nullptr};
    if (fast_taps)
    {
        for (uint32_t t = 0; t < ReverbState::MaxDelayTaps; ++t)
        {
            early_tap_ptrs[t] = init_tap_ptr(state.early_delay_times[t]);
        }
        // Note: late_tap is sampled AFTER pre_delay_line.Write(input_sample), which advances input by 1.
        Common::FixedPoint<50, 14> * next_in = pre_line.input + 1;
        if (next_in >= pre_end)
        {
            next_in = pre_base;
        }
        Common::FixedPoint<50, 14> * p = next_in - state.pre_delay_time;
        if (p < pre_base)
        {
            p += pre_line.sample_count;
        }
        if (p >= pre_end)
        {
            p = pre_base + ((p - pre_base) % (pre_line.sample_count_max + 1));
        }
        late_tap_ptr = p;
    }

    std::array<int64_t, REVERB_BLOCK_SAMPLES> input_sums{};
    std::array<std::array<int64_t, REVERB_BLOCK_SAMPLES>, NumChannels> dry_blk{};

    for (uint32_t block_start = 0; block_start < sample_count; block_start += REVERB_BLOCK_SAMPLES)
    {
        const uint32_t block_len = (std::min)(REVERB_BLOCK_SAMPLES, sample_count - block_start);

        // Precompute dry samples (inputs[ch][i] * dry_gain) and channel input sums.
        for (uint32_t ch = 0; ch < NumChannels; ++ch)
        {
            ReverbDry(in_ptrs[ch] + block_start, dry_blk[ch].data(), block_len, dry_gain_raw);
        }
        if constexpr (NumChannels == 1)
        {
            for (uint32_t i = 0; i < block_len; ++i)
            {
                input_sums[i] = in_ptrs[0][block_start + i];
            }
        }
        else if constexpr (NumChannels == 2)
        {
            ReverbSum2(in_ptrs[0] + block_start, in_ptrs[1] + block_start, input_sums.data(), block_len);
        }
        else if constexpr (NumChannels == 4)
        {
            ReverbSum2(in_ptrs[0] + block_start, in_ptrs[1] + block_start, input_sums.data(), block_len);
            ReverbAcc2(in_ptrs[2] + block_start, in_ptrs[3] + block_start, input_sums.data(), block_len);
        }
        else if constexpr (NumChannels == 6)
        {
            ReverbSum2(in_ptrs[0] + block_start, in_ptrs[1] + block_start, input_sums.data(), block_len);
            ReverbAcc2(in_ptrs[2] + block_start, in_ptrs[3] + block_start, input_sums.data(), block_len);
            ReverbAcc2(in_ptrs[4] + block_start, in_ptrs[5] + block_start, input_sums.data(), block_len);
        }

        for (uint32_t i = 0; i < block_len; ++i)
        {
            std::array<Common::FixedPoint<50, 14>, NumChannels> output_samples{};

            if (fast_taps)
            {
                for (uint32_t early_tap = 0; early_tap < ReverbState::MaxDelayTaps; ++early_tap)
                {
                    Common::FixedPoint<50, 14> * tp = early_tap_ptrs[early_tap];
                    const Common::FixedPoint<50, 14> sample{*tp * early_gains[early_tap]};
                    if (++tp >= pre_end)
                    {
                        tp = pre_base;
                    }
                    early_tap_ptrs[early_tap] = tp;
                    output_samples[tap_indexes[early_tap]] += sample;
                    if constexpr (NumChannels == 6)
                    {
                        output_samples[static_cast<uint32_t>(Channels::LFE)] += sample;
                    }
                }
            }
            else
            {
                for (uint32_t early_tap = 0; early_tap < ReverbState::MaxDelayTaps; ++early_tap)
                {
                    const Common::FixedPoint<50, 14> sample{
                        pre_line.TapOut(state.early_delay_times[early_tap]) * early_gains[early_tap]};
                    output_samples[tap_indexes[early_tap]] += sample;
                    if constexpr (NumChannels == 6)
                    {
                        output_samples[static_cast<uint32_t>(Channels::LFE)] += sample;
                    }
                }
            }

            if constexpr (NumChannels == 6)
            {
                output_samples[static_cast<uint32_t>(Channels::LFE)] *= lfe_scale;
            }

            const Common::FixedPoint<50, 14> input_sample{
                Common::FixedPoint<50, 14>::from_base((input_sums[i] << 14) << 6) * base_gain};
            pre_line.Write(input_sample);

            for (uint32_t l = 0; l < ReverbState::MaxDelayLines; ++l)
            {
                prev_fb[l] = prev_fb[l] * hf_prev_gain[l] + state.fdn_delay_lines[l].Read() * hf_gain[l];
            }

            Common::FixedPoint<50, 14> pre_delay_sample{};
            if (fast_taps)
            {
                pre_delay_sample = *late_tap_ptr * late_gain;
                if (++late_tap_ptr >= pre_end)
                {
                    late_tap_ptr = pre_base;
                }
            }
            else
            {
                pre_delay_sample = pre_line.TapOut(state.pre_delay_time) * late_gain;
            }

            const std::array<Common::FixedPoint<50, 14>, ReverbState::MaxDelayLines> mix_matrix{
                prev_fb[2] + prev_fb[1] + pre_delay_sample,
                -prev_fb[0] - prev_fb[3] + pre_delay_sample,
                prev_fb[0] - prev_fb[3] + pre_delay_sample,
                prev_fb[1] - prev_fb[2] + pre_delay_sample,
            };

            std::array<Common::FixedPoint<50, 14>, ReverbState::MaxDelayLines> allpass_samples{};
            for (uint32_t l = 0; l < ReverbState::MaxDelayLines; ++l)
            {
                allpass_samples[l] = Axfx2AllPassTick(state.decay_delay_lines[l], state.fdn_delay_lines[l], mix_matrix[l]);
            }

            const uint32_t sample_index = block_start + i;
            if constexpr (NumChannels == 6)
            {
                const std::array<Common::FixedPoint<50, 14>, MaxChannels> allpass_outputs{
                    allpass_samples[0],
                    allpass_samples[1],
                    allpass_samples[2] - allpass_samples[3],
                    allpass_samples[3],
                    allpass_samples[2],
                    allpass_samples[3],
                };

                for (uint32_t channel = 0; channel < NumChannels; ++channel)
                {
                    const Common::FixedPoint<50, 14> in_sample =
                        Common::FixedPoint<50, 14>::from_base(dry_blk[channel][i]);

                    Common::FixedPoint<50, 14> allpass{};
                    if (channel == static_cast<uint32_t>(Channels::Center))
                    {
                        allpass = state.center_delay_line.Tick(allpass_outputs[channel] * center_scale);
                    }
                    else
                    {
                        allpass = allpass_outputs[channel];
                    }

                    const Common::FixedPoint<50, 14> out_sample{((output_samples[channel] + allpass) * wet_gain) / 64};
                    out_ptrs[channel][sample_index] = (in_sample + out_sample).to_int();
                }
            }
            else
            {
                for (uint32_t channel = 0; channel < NumChannels; ++channel)
                {
                    const Common::FixedPoint<50, 14> in_sample =
                        Common::FixedPoint<50, 14>::from_base(dry_blk[channel][i]);
                    const Common::FixedPoint<50, 14> out_sample{((output_samples[channel] + allpass_samples[channel]) * wet_gain) / 64};
                    out_ptrs[channel][sample_index] = (in_sample + out_sample).to_int();
                }
            }
        }
    }

    state.prev_feedback_output = prev_fb;
}

static void ApplyReverbEffect(const ReverbParameterVersion2 & params, ReverbState & state, const bool enabled, std::span<std::span<const int32_t>> inputs, std::span<std::span<int32_t>> outputs, const uint32_t sample_count)
{
    if (enabled)
    {
        switch (params.channel_count)
        {
        case 0:
            return;
        case 1:
            ApplyReverbEffect<1>(params, state, inputs, outputs, sample_count);
            break;
        case 2:
            ApplyReverbEffect<2>(params, state, inputs, outputs, sample_count);
            break;
        case 4:
            ApplyReverbEffect<4>(params, state, inputs, outputs, sample_count);
            break;
        case 6:
            ApplyReverbEffect<6>(params, state, inputs, outputs, sample_count);
            break;
        default:
            ApplyReverbEffectBypass(inputs, outputs, params.channel_count, sample_count);
            break;
        }
    }
    else
    {
        ApplyReverbEffectBypass(inputs, outputs, params.channel_count, sample_count);
    }
}

void ReverbCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("ReverbCommand\n\tenabled {} long_size_pre_delay_supported {}\n\tinputs: ", effect_enabled, long_size_pre_delay_supported);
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

void ReverbCommand::Process(const CommandListProcessor & processor)
{
    std::array<std::span<const int32_t>, MaxChannels> input_buffers{};
    std::array<std::span<int32_t>, MaxChannels> output_buffers{};

    for (uint32_t i = 0; i < parameter.channel_count; i++)
    {
        input_buffers[i] = processor.mix_buffers.subspan(inputs[i] * processor.sample_count, processor.sample_count);
        output_buffers[i] = processor.mix_buffers.subspan(outputs[i] * processor.sample_count, processor.sample_count);
    }

    ReverbState * state_{processor.WorkbufferAt<ReverbState>(state)};

    if (effect_enabled)
    {
        bool needs_init = state_->pre_delay_line.buffer.empty();

        if (needs_init || parameter.state == EffectParameterState::Initialized)
        {
            InitializeReverbEffect(parameter, *state_, workbuffer, long_size_pre_delay_supported);
        }
        else if (parameter.state == EffectParameterState::Updating)
        {
            UpdateReverbEffectParameter(parameter, *state_);
        }
    }
    ApplyReverbEffect(parameter, *state_, effect_enabled, input_buffers, output_buffers, processor.sample_count);
}

bool ReverbCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
