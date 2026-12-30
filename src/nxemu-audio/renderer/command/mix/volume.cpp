// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "module_common/log.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/gain.h"
#include "nxemu-audio/renderer/command/mix/volume.h"

template <uint32_t Q>
static void ApplyUniformGain(std::span<int32_t> output, std::span<const int32_t> input, const float volume, const uint32_t sample_count)
{
    if (volume == 1.0f)
    {
        std::memcpy(output.data(), input.data(), input.size_bytes());
    }
    else
    {
        AudioCore::Renderer::ApplyGain<Q, false>(output, input, volume, 0.0f, sample_count);
    }
}

void VolumeCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("VolumeCommand");
    string += fmt::format("\n\tinput {:02X}", input_index);
    string += fmt::format("\n\toutput {:02X}", output_index);
    string += fmt::format("\n\tvolume {:.8f}", volume);
    string += "\n";
}

void VolumeCommand::Process(const CommandListProcessor & processor)
{
    if (input_index == output_index && volume == 1.0f)
    {
        return;
    }

    std::span<int32_t> output{processor.mix_buffers.subspan(output_index * processor.sample_count, processor.sample_count)};
    std::span<int32_t> input{processor.mix_buffers.subspan(input_index * processor.sample_count, processor.sample_count)};

    switch (precision)
    {
    case 15:
        ApplyUniformGain<15>(output, input, volume, processor.sample_count);
        break;

    case 23:
        ApplyUniformGain<23>(output, input, volume, processor.sample_count);
        break;

    default:
        LOG_ERROR(Service_Audio, "Invalid precision {}", precision);
        break;
    }
}

bool VolumeCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
