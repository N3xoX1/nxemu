// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/renderer/command/mix/mix_ramp_grouped.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/mix_ramp.h"
#include "yuzu_common/logging/log.h"

void MixRampGroupedCommand::Dump(const CommandListProcessor & processor, std::string & string)
{
    string += "MixRampGroupedCommand";
    for (uint32_t i = 0; i < buffer_count; i++)
    {
        string += fmt::format("\n\t{}", i);
        const float ramp{(volumes[i] - prev_volumes[i]) / static_cast<float>(processor.sample_count)};
        string += fmt::format("\n\t\tinput {:02X}", inputs[i]);
        string += fmt::format("\n\t\toutput {:02X}", outputs[i]);
        string += fmt::format("\n\t\tvolume {:.8f}", volumes[i]);
        string += fmt::format("\n\t\tprev_volume {:.8f}", prev_volumes[i]);
        string += fmt::format("\n\t\tramp {:.8f}", ramp);
        string += "\n";
    }
}

void MixRampGroupedCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> prev_samples = {processor.WorkbufferAt<int32_t>(previous_samples), MaxMixBuffers};

    for (uint32_t i = 0; i < buffer_count; i++)
    {
        int32_t last_sample{0};
        if (prev_volumes[i] != 0.0f || volumes[i] != 0.0f)
        {
            const std::span<int32_t> output{processor.mix_buffers.subspan(outputs[i] * processor.sample_count, processor.sample_count)};
            const std::span<int32_t> input{processor.mix_buffers.subspan(inputs[i] * processor.sample_count, processor.sample_count)};
            const float ramp{(volumes[i] - prev_volumes[i]) / static_cast<float>(processor.sample_count)};

            if (prev_volumes[i] == 0.0f && ramp == 0.0f)
            {
                prev_samples[i] = 0;
                continue;
            }

            switch (precision)
            {
            case 15:
                last_sample = ApplyMixRamp<15>(output, input, prev_volumes[i], ramp, processor.sample_count);
                break;
            case 23:
                last_sample = ApplyMixRamp<23>(output, input, prev_volumes[i], ramp, processor.sample_count);
                break;
            default:
                LOG_ERROR(Service_Audio, "Invalid precision {}", precision);
                break;
            }
        }

        prev_samples[i] = last_sample;
    }
}

bool MixRampGroupedCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
