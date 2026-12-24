// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/renderer/command/effect/biquad_filter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/voice/voice_state.h"
#include "yuzu_common/logging/formatter.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <numeric>

namespace
{
bool IsFinite(float value)
{
    return std::isfinite(value);
}

void ResetNonFiniteState(std::array<double, 4> & state)
{
    if (!std::all_of(state.begin(), state.end(), [](double value) { return std::isfinite(value); }))
    {
        state = {};
    }
}
} // namespace
void ApplyBiquadFilterFloat(std::span<int32_t> output, std::span<const int32_t> input, std::array<int16_t, 3> & b_, std::array<int16_t, 2> & a_, VoiceState::BiquadFilterState & state, const uint32_t sample_count)
{
    constexpr double min{(std::numeric_limits<int32_t>::min)()};
    constexpr double max{(std::numeric_limits<int32_t>::max)()};
    std::array<double, 3> b{Common::FixedPoint<50, 14>::from_base(b_[0]).to_double(), Common::FixedPoint<50, 14>::from_base(b_[1]).to_double(), Common::FixedPoint<50, 14>::from_base(b_[2]).to_double()};
    std::array<double, 2> a{Common::FixedPoint<50, 14>::from_base(a_[0]).to_double(), Common::FixedPoint<50, 14>::from_base(a_[1]).to_double()};
    std::array<double, 4> s{std::bit_cast<double>(state.s0), std::bit_cast<double>(state.s1), std::bit_cast<double>(state.s2), std::bit_cast<double>(state.s3)};
    ResetNonFiniteState(s);

    for (uint32_t i = 0; i < sample_count; i++)
    {
        double in_sample{static_cast<double>(input[i])};
        double sample{in_sample * b[0] + s[0] * b[1] + s[1] * b[2] + s[2] * a[0] + s[3] * a[1]};
        if (!std::isfinite(sample))
        {
            sample = 0.0;
            s = {};
        }

        output[i] = static_cast<int32_t>(std::clamp(sample, min, max));

        s[1] = s[0];
        s[0] = in_sample;
        s[3] = s[2];
        s[2] = sample;
    }

    state.s0 = std::bit_cast<int64_t>(s[0]);
    state.s1 = std::bit_cast<int64_t>(s[1]);
    state.s2 = std::bit_cast<int64_t>(s[2]);
    state.s3 = std::bit_cast<int64_t>(s[3]);
}

void ApplyBiquadFilterFloat2(std::span<int32_t> output, std::span<const int32_t> input, std::array<float, 3> & b, std::array<float, 2> & a, VoiceState::BiquadFilterState & state, const uint32_t sample_count)
{
    if (!std::all_of(b.begin(), b.end(), IsFinite) || !std::all_of(a.begin(), a.end(), IsFinite))
    {
        // Bypass malformed coefficients and discard contaminated history.
        std::copy_n(input.begin(), sample_count, output.begin());
        state = {};
        return;
    }
    constexpr double min{std::numeric_limits<int32_t>::min()};
    constexpr double max{std::numeric_limits<int32_t>::max()};

    std::array<double, 3> b_double{static_cast<double>(b[0]), static_cast<double>(b[1]), static_cast<double>(b[2])};
    std::array<double, 2> a_double{static_cast<double>(a[0]), static_cast<double>(a[1])};
    std::array<double, 4> s{std::bit_cast<double>(state.s0), std::bit_cast<double>(state.s1), std::bit_cast<double>(state.s2), std::bit_cast<double>(state.s3)};
    ResetNonFiniteState(s);

    for (uint32_t i = 0; i < sample_count; i++)
    {
        double in_sample{static_cast<double>(input[i])};
        double sample{in_sample * b_double[0] + s[0] * b_double[1] + s[1] * b_double[2] + s[2] * a_double[0] + s[3] * a_double[1]};
        if (!std::isfinite(sample))
        {
            sample = 0.0;
            s = {};
        }

        output[i] = static_cast<int32_t>(std::clamp(sample, min, max));

        s[1] = s[0];
        s[0] = in_sample;
        s[3] = s[2];
        s[2] = sample;
    }

    state.s0 = std::bit_cast<int64_t>(s[0]);
    state.s1 = std::bit_cast<int64_t>(s[1]);
    state.s2 = std::bit_cast<int64_t>(s[2]);
    state.s3 = std::bit_cast<int64_t>(s[3]);
}

static void ApplyBiquadFilterInt(std::span<int32_t> output, std::span<const int32_t> input, std::array<int16_t, 3> & b, std::array<int16_t, 2> & a, VoiceState::BiquadFilterState & state, const uint32_t sample_count)
{
    constexpr int64_t min{(std::numeric_limits<int32_t>::min)()};
    constexpr int64_t max{(std::numeric_limits<int32_t>::max)()};

    for (uint32_t i = 0; i < sample_count; i++)
    {
        const int64_t in_sample{input[i]};
        const int64_t sample{in_sample * b[0] + state.s0};
        const int64_t out_sample{std::clamp<int64_t>((sample + (1 << 13)) >> 14, min, max)};

        output[i] = static_cast<int32_t>(out_sample);

        state.s0 = state.s1 + b[1] * in_sample + a[0] * out_sample;
        state.s1 = b[2] * in_sample + a[1] * out_sample;
    }
}

void BiquadFilterCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("BiquadFilterCommand\n\tinput {:02X} output {:02X} needs_init {} use_float_processing {}\n", input, output, needs_init, use_float_processing);
}

void BiquadFilterCommand::Process(const CommandListProcessor & processor)
{
    // Verify the generated command before touching the filter state or indexing the mix buffers.
    // This also protects voice commands, which bypass effect parameter validation.
    if (state == 0 || input < 0 || output < 0 || processor.sample_count == 0)
    {
        return;
    }
    const uint64_t available_buffers = std::min<uint64_t>(processor.buffer_count, processor.mix_buffers.size() / processor.sample_count);
    if (static_cast<uint64_t>(input) >= available_buffers || static_cast<uint64_t>(output) >= available_buffers)
    {
        return;
    }
    VoiceState::BiquadFilterState * state_{processor.WorkbufferAt<VoiceState::BiquadFilterState>(state)};
    if (needs_init)
    {
        *state_ = {};
    }

    std::span<int32_t> input_buffer{processor.mix_buffers.subspan(input * processor.sample_count, processor.sample_count)};
    std::span<int32_t> output_buffer{processor.mix_buffers.subspan(output * processor.sample_count, processor.sample_count)};

    if (use_float_processing)
    {
        if (use_float_coefficients)
        {
            ApplyBiquadFilterFloat2(output_buffer, input_buffer, biquad_float.numerator, biquad_float.denominator, *state_, processor.sample_count);
        }
        else
        {
            ApplyBiquadFilterFloat(output_buffer, input_buffer, biquad.b, biquad.a, *state_, processor.sample_count);
        }
    }
    else
    {
        ApplyBiquadFilterInt(output_buffer, input_buffer, biquad.b, biquad.a, *state_, processor.sample_count);
    }
}

bool BiquadFilterCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
