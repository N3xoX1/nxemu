// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "yuzu_audio_core/renderer/command/effect/biquad_filter.h"
#include "yuzu_audio_core/renderer/voice/voice_state.h"
#include <algorithm>
#include <cstddef>
#include <cmath>
#include <numeric>
#include <bit>
#include "yuzu_common/logging/formatter.h"

namespace AudioCore::Renderer {
namespace {
void ResetNonFiniteState(std::array<f64, 4>& state) {
    if (!std::all_of(state.begin(), state.end(), [](f64 value) { return std::isfinite(value); })) {
        state = {};
    }
}
} // namespace
/**
 * Biquad filter float implementation.
 *
 * @param output       - Output container for filtered samples.
 * @param input        - Input container for samples to be filtered.
 * @param b            - Feedforward coefficients.
 * @param a            - Feedback coefficients.
 * @param state        - State to track previous samples between calls.
 * @param sample_count - Number of samples to process.
 */
void ApplyBiquadFilterFloat(std::span<s32> output, std::span<const s32> input,
                            std::array<s16, 3>& b_, std::array<s16, 2>& a_,
                            VoiceState::BiquadFilterState& state, const u32 sample_count) {
    constexpr f64 min{(std::numeric_limits<s32>::min)()};
    constexpr f64 max{(std::numeric_limits<s32>::max)()};
    std::array<f64, 3> b{Common::FixedPoint<50, 14>::from_base(b_[0]).to_double(),
                         Common::FixedPoint<50, 14>::from_base(b_[1]).to_double(),
                         Common::FixedPoint<50, 14>::from_base(b_[2]).to_double()};
    std::array<f64, 2> a{Common::FixedPoint<50, 14>::from_base(a_[0]).to_double(),
                         Common::FixedPoint<50, 14>::from_base(a_[1]).to_double()};
    std::array<f64, 4> s{std::bit_cast<f64>(state.s0), std::bit_cast<f64>(state.s1),
                         std::bit_cast<f64>(state.s2), std::bit_cast<f64>(state.s3)};
    ResetNonFiniteState(s);

    for (u32 i = 0; i < sample_count; i++) {
        f64 in_sample{static_cast<f64>(input[i])};
        auto sample{in_sample * b[0] + s[0] * b[1] + s[1] * b[2] + s[2] * a[0] + s[3] * a[1]};
        if (!std::isfinite(sample)) {
            sample = 0.0;
            s = {};
        }

        output[i] = static_cast<s32>(std::clamp(sample, min, max));

        s[1] = s[0];
        s[0] = in_sample;
        s[3] = s[2];
        s[2] = sample;
    }

    state.s0 = std::bit_cast<s64>(s[0]);
    state.s1 = std::bit_cast<s64>(s[1]);
    state.s2 = std::bit_cast<s64>(s[2]);
    state.s3 = std::bit_cast<s64>(s[3]);
}

/**
 * Biquad filter float implementation with native float coefficients.
 */
void ApplyBiquadFilterFloat2(std::span<s32> output, std::span<const s32> input,
                             std::array<f32, 3>& b, std::array<f32, 2>& a,
                             VoiceState::BiquadFilterState& state, const u32 sample_count) {
    const auto finite = [](f32 value) { return std::isfinite(value); };
    if (!std::all_of(b.begin(), b.end(), finite) || !std::all_of(a.begin(), a.end(), finite)) {
        // Bypass malformed coefficients and discard contaminated history.
        std::copy_n(input.begin(), sample_count, output.begin());
        state = {};
        return;
    }
    constexpr f64 min{std::numeric_limits<s32>::min()};
    constexpr f64 max{std::numeric_limits<s32>::max()};

    std::array<f64, 3> b_double{static_cast<f64>(b[0]), static_cast<f64>(b[1]),
                                static_cast<f64>(b[2])};
    std::array<f64, 2> a_double{static_cast<f64>(a[0]), static_cast<f64>(a[1])};
    std::array<f64, 4> s{std::bit_cast<f64>(state.s0), std::bit_cast<f64>(state.s1),
                         std::bit_cast<f64>(state.s2), std::bit_cast<f64>(state.s3)};
    ResetNonFiniteState(s);

    for (u32 i = 0; i < sample_count; i++) {
        f64 in_sample{static_cast<f64>(input[i])};
        auto sample{in_sample * b_double[0] + s[0] * b_double[1] + s[1] * b_double[2] +
                    s[2] * a_double[0] + s[3] * a_double[1]};
        if (!std::isfinite(sample)) {
            sample = 0.0;
            s = {};
        }

        output[i] = static_cast<s32>(std::clamp(sample, min, max));

        s[1] = s[0];
        s[0] = in_sample;
        s[3] = s[2];
        s[2] = sample;
    }

    state.s0 = std::bit_cast<s64>(s[0]);
    state.s1 = std::bit_cast<s64>(s[1]);
    state.s2 = std::bit_cast<s64>(s[2]);
    state.s3 = std::bit_cast<s64>(s[3]);
}

/**
 * Biquad filter s32 implementation.
 *
 * @param output       - Output container for filtered samples.
 * @param input        - Input container for samples to be filtered.
 * @param b            - Feedforward coefficients.
 * @param a            - Feedback coefficients.
 * @param state        - State to track previous samples between calls.
 * @param sample_count - Number of samples to process.
 */
static void ApplyBiquadFilterInt(std::span<s32> output, std::span<const s32> input,
                                 std::array<s16, 3>& b, std::array<s16, 2>& a,
                                 VoiceState::BiquadFilterState& state, const u32 sample_count) {
    constexpr s64 min{(std::numeric_limits<s32>::min)()};
    constexpr s64 max{(std::numeric_limits<s32>::max)()};

    for (u32 i = 0; i < sample_count; i++) {
        const s64 in_sample{input[i]};
        const s64 sample{in_sample * b[0] + state.s0};
        const s64 out_sample{std::clamp<s64>((sample + (1 << 13)) >> 14, min, max)};

        output[i] = static_cast<s32>(out_sample);

        state.s0 = state.s1 + b[1] * in_sample + a[0] * out_sample;
        state.s1 = b[2] * in_sample + a[1] * out_sample;
    }
}

void BiquadFilterCommand::Dump(
    [[maybe_unused]] const AudioRenderer::CommandListProcessor& processor, std::string& string) {
    string += fmt::format(
        "BiquadFilterCommand\n\tinput {:02X} output {:02X} needs_init {} use_float_processing {}\n",
        input, output, needs_init, use_float_processing);
}

void BiquadFilterCommand::Process(const AudioRenderer::CommandListProcessor& processor) {
    // Verify the generated command before touching the filter state or indexing the mix buffers.
    // This also protects voice commands, which bypass effect parameter validation.
    if (state == 0 || input < 0 || output < 0 || processor.sample_count == 0) {
        return;
    }
    const std::size_t available_buffers =
        std::min(static_cast<std::size_t>(processor.buffer_count),
                 processor.mix_buffers.size() / processor.sample_count);
    if (static_cast<std::size_t>(input) >= available_buffers ||
        static_cast<std::size_t>(output) >= available_buffers) {
        return;
    }
    VoiceState::BiquadFilterState* state_{processor.WorkbufferAt<VoiceState::BiquadFilterState>(state)};
    if (needs_init) {
        *state_ = {};
    }

    auto input_buffer{
        processor.mix_buffers.subspan(input * processor.sample_count, processor.sample_count)};
    auto output_buffer{
        processor.mix_buffers.subspan(output * processor.sample_count, processor.sample_count)};

    if (use_float_processing) {
        // REV15+: Use native float coefficients if available
        if (use_float_coefficients) {
            ApplyBiquadFilterFloat2(output_buffer, input_buffer, biquad_float.numerator,
                                    biquad_float.denominator, *state_, processor.sample_count);
        } else {
            ApplyBiquadFilterFloat(output_buffer, input_buffer, biquad.b, biquad.a, *state_,
                                   processor.sample_count);
        }
    } else {
        ApplyBiquadFilterInt(output_buffer, input_buffer, biquad.b, biquad.a, *state_,
                             processor.sample_count);
    }
}

bool BiquadFilterCommand::Verify(const AudioRenderer::CommandListProcessor& processor) {
    return true;
}

} // namespace AudioCore::Renderer
