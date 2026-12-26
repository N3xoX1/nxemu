// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/sink/device.h"
#include "nxemu-audio/sink/sink.h"
#include "yuzu_common/logging/formatter.h"

void DeviceSinkCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("DeviceSinkCommand\n\t{} session {} input_count {}\n\tinputs: ", std::string_view(name), session_id, input_count);
    for (uint32_t i = 0; i < input_count; i++)
    {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n";
}

void DeviceSinkCommand::Process(const CommandListProcessor & processor)
{
    constexpr int32_t min = std::numeric_limits<int16_t>::min();
    constexpr int32_t max = std::numeric_limits<int16_t>::max();

    AudioSinkStream * stream{processor.GetOutputSinkStream()};
    stream->SetSystemChannels(input_count);

    AudioSinkBuffer out_buffer{
        .frames{TargetSampleCount},
        .frames_played{0},
        .tag{0},
        .consumed{false},
    };

    const std::span<const int32_t> sample_buffer_{processor.WorkbufferAt<int32_t>(sample_buffer), sample_buffer_count};
    std::array<int16_t, TargetSampleCount * MaxChannels> samples{};
    for (uint32_t channel = 0; channel < input_count; channel++)
    {
        // An input comes from the game: it can be negative, or past the end of the samples.
        const int64_t offset{static_cast<int64_t>(inputs[channel]) * static_cast<int64_t>(out_buffer.frames)};
        if (offset < 0 || static_cast<uint64_t>(offset) + out_buffer.frames > sample_buffer_.size())
        {
            continue;
        }

        for (uint32_t index = 0; index < out_buffer.frames; index++)
        {
            samples[index * input_count + channel] = static_cast<int16_t>(std::clamp(sample_buffer_[offset + index], min, max));
        }
    }

    out_buffer.tag = reinterpret_cast<uint64_t>(samples.data());
    stream->AppendBuffer(out_buffer, {samples.data(), out_buffer.frames * input_count});

    if (stream->IsPaused())
    {
        stream->Start();
    }
}

bool DeviceSinkCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
