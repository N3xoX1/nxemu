// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "yuzu_audio_core/renderer/command/performance/performance.h"
#include "yuzu_common/logging/formatter.h"

namespace AudioCore::Renderer {

void PerformanceCommand::Dump([[maybe_unused]] const AudioRenderer::CommandListProcessor& processor,
                              std::string& string) {
    string += fmt::format("PerformanceCommand\n\tstate {}\n", static_cast<u32>(state));
}

void PerformanceCommand::Process(const AudioRenderer::CommandListProcessor& processor) {
    const u32 elapsed{static_cast<u32>(processor.host->GlobalTimeUs() - processor.start_time -
                                        processor.current_processing_time)};
    if (state == PerformanceState::Start) {
        *processor.WorkbufferAt<u32>(entry_start_time) = elapsed;
    } else if (state == PerformanceState::Stop) {
        *processor.WorkbufferAt<u32>(entry_processed_time) = elapsed;
        (*processor.WorkbufferAt<u32>(header_entry_count))++;
    }
}

bool PerformanceCommand::Verify(const AudioRenderer::CommandListProcessor& processor) {
    return true;
}

} // namespace AudioCore::Renderer
