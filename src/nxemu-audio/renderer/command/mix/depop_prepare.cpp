// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/renderer/command/mix/depop_prepare.h"
#include "nxemu-audio/renderer/voice/voice_state.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/logging/formatter.h"

namespace AudioCore::Renderer {

void DepopPrepareCommand::Dump(
    [[maybe_unused]] const AudioRenderer::CommandListProcessor& processor, std::string& string) {
    string += fmt::format("DepopPrepareCommand\n\tinputs: ");
    const auto count{std::min(buffer_count, static_cast<u32>(MaxMixBuffers))};
    for (u32 i = 0; i < count; i++) {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n";
}

void DepopPrepareCommand::Process(const AudioRenderer::CommandListProcessor& processor) {
    s32* samples{processor.WorkbufferAt<s32>(previous_samples)};
    s32* buffer{processor.WorkbufferAt<s32>(depop_buffer)};

    // inputs has MaxMixBuffers entries; never run past it. A negative input
    // marks a mix buffer that lies outside the depop buffer (see
    // CommandBuffer::GenerateDepopPrepareCommand) and is skipped.
    const auto count{std::min(buffer_count, static_cast<u32>(MaxMixBuffers))};
    for (u32 i = 0; i < count; i++) {
        if (samples[i] && inputs[i] >= 0) {
            buffer[inputs[i]] += samples[i];
            samples[i] = 0;
        }
    }
}

bool DepopPrepareCommand::Verify(const AudioRenderer::CommandListProcessor& processor) {
    return true;
}

} // namespace AudioCore::Renderer
