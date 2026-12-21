// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "yuzu_audio_core/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"
#include "yuzu_audio_core/renderer/fixed_point.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

/**
 * AudioRenderer command for depopping a mix buffer.
 * Adds a cumulation of previous samples to the current mix buffer with a decay.
 */
struct DepopForMixBuffersCommand : CommandHeader {
    /**
     * Print this command's information to a string.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @param string    - The string to print into.
     */
    void Dump(const AudioRenderer::CommandListProcessor& processor, std::string& string);

    /**
     * Process this command.
     *
     * @param processor - The CommandListProcessor processing this command.
     */
    void Process(const AudioRenderer::CommandListProcessor& processor);

    /**
     * Verify this command's data is valid.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @return True if the command is valid, otherwise false.
     */
    bool Verify(const AudioRenderer::CommandListProcessor& processor);

    /// Starting input mix buffer index
    u32 input;
    /// Number of mix buffers to depop
    u32 count;
    /// Amount to decay the depop sample for each new sample
    Common::FixedPoint<49, 15> decay;
    /// Address of the depop buffer, holding the last sample for every mix buffer
    WorkbufferOffset depop_buffer{NoWorkbufferOffset};
};

} // namespace AudioCore::Renderer
