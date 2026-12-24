// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/volume_ramp.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/logging/log.h"

template <uint32_t Q>
static void ApplyLinearEnvelopeGain(std::span<int32_t> output, std::span<const int32_t> input, const float volume, const float ramp_, const uint32_t sample_count)
{
    if (volume == 0.0f && ramp_ == 0.0f)
    {
        std::memset(output.data(), 0, output.size_bytes());
    }
    else if (volume == 1.0f && ramp_ == 0.0f)
    {
        std::memcpy(output.data(), input.data(), output.size_bytes());
    }
    else if (ramp_ == 0.0f)
    {
        const Common::FixedPoint<64 - Q, Q> gain{volume};
        for (uint32_t i = 0; i < sample_count; i++)
        {
            output[i] = (input[i] * gain).to_int();
        }
    }
    else
    {
        Common::FixedPoint<64 - Q, Q> gain{volume};
        const Common::FixedPoint<64 - Q, Q> ramp{ramp_};
        for (uint32_t i = 0; i < sample_count; i++)
        {
            output[i] = (input[i] * gain).to_int();
            gain += ramp;
        }
    }
}

void VolumeRampCommand::Dump(const CommandListProcessor & processor, std::string & string)
{
    const float ramp{(volume - prev_volume) / static_cast<float>(processor.sample_count)};
    string += fmt::format("VolumeRampCommand");
    string += fmt::format("\n\tinput {:02X}", input_index);
    string += fmt::format("\n\toutput {:02X}", output_index);
    string += fmt::format("\n\tvolume {:.8f}", volume);
    string += fmt::format("\n\tprev_volume {:.8f}", prev_volume);
    string += fmt::format("\n\tramp {:.8f}", ramp);
    string += "\n";
}

void VolumeRampCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> output{processor.mix_buffers.subspan(output_index * processor.sample_count, processor.sample_count)};
    std::span<int32_t> input{processor.mix_buffers.subspan(input_index * processor.sample_count, processor.sample_count)};
    const float ramp{(volume - prev_volume) / static_cast<float>(processor.sample_count)};

    if (input_index == output_index && prev_volume == 1.0f && ramp == 0.0f)
    {
        return;
    }

    switch (precision)
    {
    case 15:
        ApplyLinearEnvelopeGain<15>(output, input, prev_volume, ramp, processor.sample_count);
        break;

    case 23:
        ApplyLinearEnvelopeGain<23>(output, input, prev_volume, ramp, processor.sample_count);
        break;

    default:
        LOG_ERROR(Service_Audio, "Invalid precision {}", precision);
        break;
    }
}

bool VolumeRampCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
