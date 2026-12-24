// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <vector>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/sink/circular_buffer.h"
#include "yuzu_common/logging/formatter.h"
#include <nxemu-module-spec/cpu.h>

void CircularBufferSinkCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("CircularBufferSinkCommand\n\tinput_count {} ring size {:04X} ring pos {:04X}\n\tinputs: ", input_count, size, pos);
    for (uint32_t i = 0; i < input_count; i++)
    {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n";
}

void CircularBufferSinkCommand::Process(const CommandListProcessor & processor)
{
    constexpr int32_t min{std::numeric_limits<int16_t>::min()};
    constexpr int32_t max{std::numeric_limits<int16_t>::max()};

    std::array<int16_t, TargetSampleCount * MaxChannels> output{};
    for (uint32_t channel = 0; channel < input_count; channel++)
    {
        std::span<int32_t> input{processor.mix_buffers.subspan(inputs[channel] * processor.sample_count, processor.sample_count)};
        for (uint32_t sample_index = 0; sample_index < processor.sample_count; sample_index++)
        {
            output[sample_index] = static_cast<int16_t>(std::clamp(input[sample_index], min, max));
        }

        processor.memory->WriteBlockUnsafe(address + pos, output.data(), processor.sample_count * sizeof(int16_t));
        pos += static_cast<uint32_t>(processor.sample_count * sizeof(int16_t));
        if (pos >= size)
        {
            pos = 0;
        }
    }
}

bool CircularBufferSinkCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
