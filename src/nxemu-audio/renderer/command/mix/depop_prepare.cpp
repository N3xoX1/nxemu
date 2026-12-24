// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/depop_prepare.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "nxemu-audio/renderer/voice/voice_state.h"
#include "yuzu_common/logging/formatter.h"

void DepopPrepareCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("DepopPrepareCommand\n\tinputs: ");
    const uint32_t count{std::min(buffer_count, static_cast<uint32_t>(MaxMixBuffers))};
    for (uint32_t i = 0; i < count; i++)
    {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n";
}

void DepopPrepareCommand::Process(const CommandListProcessor & processor)
{
    int32_t * samples{processor.WorkbufferAt<int32_t>(previous_samples)};
    int32_t * buffer{processor.WorkbufferAt<int32_t>(depop_buffer)};

    // A negative input marks a mix buffer outside the depop buffer and is skipped.
    const uint32_t count{std::min(buffer_count, static_cast<uint32_t>(MaxMixBuffers))};
    for (uint32_t i = 0; i < count; i++)
    {
        if (samples[i] && inputs[i] >= 0)
        {
            buffer[inputs[i]] += samples[i];
            samples[i] = 0;
        }
    }
}

bool DepopPrepareCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
