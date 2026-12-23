// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

struct DeviceSinkCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    char name[0x100];
    s32 session_id;                                     // Unused
    WorkbufferOffset sample_buffer{NoWorkbufferOffset}; // s32 samples
    u64 sample_buffer_count;
    u32 input_count;
    std::array<s16, MaxChannels> inputs;
};

} // namespace AudioCore::Renderer
