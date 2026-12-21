// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "yuzu_audio_core/renderer/command/icommand.h"
#include "yuzu_audio_core/renderer/performance/performance_entry_addresses.h"
#include "yuzu_audio_core/renderer/performance/performance_manager.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

/**
 * AudioRenderer command for writing AudioRenderer performance metrics back to the sysmodule.
 */
struct PerformanceCommand : CommandHeader {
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

    /// State of the performance
    PerformanceState state;
    /// u32 fields of the performance entry
    WorkbufferOffset entry_start_time{NoWorkbufferOffset};
    WorkbufferOffset entry_processed_time{NoWorkbufferOffset};
    WorkbufferOffset header_entry_count{NoWorkbufferOffset};
};

} // namespace AudioCore::Renderer
