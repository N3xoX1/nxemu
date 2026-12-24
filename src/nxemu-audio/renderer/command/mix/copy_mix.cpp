// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/copy_mix.h"
#include "yuzu_common/logging/formatter.h"

void CopyMixBufferCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("CopyMixBufferCommand\n\tinput {:02X} output {:02X}\n", input_index, output_index);
}

void CopyMixBufferCommand::Process(const CommandListProcessor & processor)
{
    std::span<int32_t> output{processor.mix_buffers.subspan(output_index * processor.sample_count, processor.sample_count)};
    std::span<int32_t> input{processor.mix_buffers.subspan(input_index * processor.sample_count, processor.sample_count)};
    std::memcpy(output.data(), input.data(), processor.sample_count * sizeof(int32_t));
}

bool CopyMixBufferCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
