// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

// Adds each mix buffer's last output sample to the depop buffer.
struct DepopPrepareCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    std::array<s16, MaxMixBuffers> inputs; // Depop buffer offset of each mix buffer
    WorkbufferOffset previous_samples{NoWorkbufferOffset};
    u32 buffer_count;
    WorkbufferOffset depop_buffer{NoWorkbufferOffset};
};

} // namespace AudioCore::Renderer
