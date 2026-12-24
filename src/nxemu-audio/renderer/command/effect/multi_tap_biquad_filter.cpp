// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/renderer/command/effect/multi_tap_biquad_filter.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/effect/biquad_filter.h"
#include "yuzu_common/logging/log.h"

void MultiTapBiquadFilterCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("MultiTapBiquadFilterCommand\n\tinput {:02X}\n\toutput {:02X}\n\tneeds_init ({}, {})\n", input, output, needs_init[0], needs_init[1]);
}

void MultiTapBiquadFilterCommand::Process(const CommandListProcessor & processor)
{
    if (filter_tap_count > MaxBiquadFilters)
    {
        LOG_ERROR(Service_Audio, "Too many filter taps! {}", filter_tap_count);
        filter_tap_count = MaxBiquadFilters;
    }

    std::span<int32_t> input_buffer{processor.mix_buffers.subspan(input * processor.sample_count, processor.sample_count)};
    std::span<int32_t> output_buffer{processor.mix_buffers.subspan(output * processor.sample_count, processor.sample_count)};

    for (uint32_t i = 0; i < filter_tap_count; i++)
    {
        const std::span<int32_t> stage_input = i == 0 ? input_buffer : output_buffer;
        VoiceState::BiquadFilterState * state{processor.WorkbufferAt<VoiceState::BiquadFilterState>(states[i])};
        if (needs_init[i])
        {
            *state = {};
        }

        if (use_float_coefficients)
        {
            ApplyBiquadFilterFloat2(output_buffer, stage_input, biquads_float[i].numerator, biquads_float[i].denominator, *state, processor.sample_count);
        }
        else
        {
            ApplyBiquadFilterFloat(output_buffer, stage_input, biquads[i].b, biquads[i].a, *state, processor.sample_count);
        }
    }
}

bool MultiTapBiquadFilterCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
