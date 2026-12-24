// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <limits>
#include <span>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/mix.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/logging/log.h"

template <uint32_t Q>
static void ApplyMix(std::span<int32_t> output, std::span<const int32_t> input, const float volume_, const uint32_t sample_count)
{
    const Common::FixedPoint<64 - Q, Q> volume{volume_};
    for (uint32_t i = 0; i < sample_count; i++)
    {
        output[i] = (output[i] + input[i] * volume).to_int();
    }
}

void MixCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("MixCommand");
    string += fmt::format("\n\tinput {:02X}", input_index);
    string += fmt::format("\n\toutput {:02X}", output_index);
    string += fmt::format("\n\tvolume {:.8f}", volume);
    string += "\n";
}

void MixCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> output{processor.mix_buffers.subspan(output_index * processor.sample_count, processor.sample_count)};
    std::span<int32_t> input{processor.mix_buffers.subspan(input_index * processor.sample_count, processor.sample_count)};

    if (volume == 0.0f)
    {
        return;
    }

    switch (precision)
    {
    case 15:
        ApplyMix<15>(output, input, volume, processor.sample_count);
        break;

    case 23:
        ApplyMix<23>(output, input, volume, processor.sample_count);
        break;

    default:
        LOG_ERROR(Service_Audio, "Invalid precision {}", precision);
        break;
    }
}

bool MixCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
