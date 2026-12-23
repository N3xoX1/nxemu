// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/clear_mix.h"
#include "yuzu_common/logging/formatter.h"

void ClearMixBufferCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("ClearMixBufferCommand\n");
}

void ClearMixBufferCommand::Process(const CommandListProcessor & processor)
{
    memset(processor.mix_buffers.data(), 0, processor.mix_buffers.size_bytes());
}

bool ClearMixBufferCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
