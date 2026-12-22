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

struct MixRampGroupedCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    u8 precision;
    u32 buffer_count;
    std::array<s16, MaxMixBuffers> inputs;
    std::array<s16, MaxMixBuffers> outputs;
    std::array<f32, MaxMixBuffers> prev_volumes;
    std::array<f32, MaxMixBuffers> volumes;
    WorkbufferOffset previous_samples{NoWorkbufferOffset}; // For depopping
};

} // namespace AudioCore::Renderer
