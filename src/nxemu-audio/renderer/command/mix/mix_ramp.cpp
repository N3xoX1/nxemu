// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/renderer/command/mix/mix_ramp.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/logging/log.h"

template <uint32_t Q>
int32_t ApplyMixRamp(std::span<int32_t> output, std::span<const int32_t> input, const float volume_, const float ramp_, const uint32_t sample_count)
{
    Common::FixedPoint<64 - Q, Q> volume{volume_};
    Common::FixedPoint<64 - Q, Q> sample{0};

    if (ramp_ == 0.0f)
    {
        for (uint32_t i = 0; i < sample_count; i++)
        {
            sample = input[i] * volume;
            output[i] = (output[i] + sample).to_int();
        }
    }
    else
    {
        Common::FixedPoint<64 - Q, Q> ramp{ramp_};
        for (uint32_t i = 0; i < sample_count; i++)
        {
            sample = input[i] * volume;
            output[i] = (output[i] + sample).to_int();
            volume += ramp;
        }
    }
    return sample.to_int();
}

template int32_t ApplyMixRamp<15>(std::span<int32_t>, std::span<const int32_t>, float, float, uint32_t);
template int32_t ApplyMixRamp<23>(std::span<int32_t>, std::span<const int32_t>, float, float, uint32_t);

void MixRampCommand::Dump(const CommandListProcessor & processor, std::string & string)
{
    const float ramp{(volume - prev_volume) / static_cast<float>(processor.sample_count)};
    string += fmt::format("MixRampCommand");
    string += fmt::format("\n\tinput {:02X}", input_index);
    string += fmt::format("\n\toutput {:02X}", output_index);
    string += fmt::format("\n\tvolume {:.8f}", volume);
    string += fmt::format("\n\tprev_volume {:.8f}", prev_volume);
    string += fmt::format("\n\tramp {:.8f}", ramp);
    string += "\n";
}

void MixRampCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> output{processor.mix_buffers.subspan(output_index * processor.sample_count, processor.sample_count)};
    std::span<int32_t> input{processor.mix_buffers.subspan(input_index * processor.sample_count, processor.sample_count)};
    const float ramp{(volume - prev_volume) / static_cast<float>(processor.sample_count)};
    int32_t * prev_sample_ptr{processor.WorkbufferAt<int32_t>(previous_sample)};

    if (prev_volume == 0.0f && ramp == 0.0f)
    {
        *prev_sample_ptr = 0;
        return;
    }

    switch (precision)
    {
    case 15:
        *prev_sample_ptr = ApplyMixRamp<15>(output, input, prev_volume, ramp, processor.sample_count);
        break;

    case 23:
        *prev_sample_ptr = ApplyMixRamp<23>(output, input, prev_volume, ramp, processor.sample_count);
        break;

    default:
        LOG_ERROR(Service_Audio, "Invalid precision {}", precision);
        break;
    }
}

bool MixRampCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
