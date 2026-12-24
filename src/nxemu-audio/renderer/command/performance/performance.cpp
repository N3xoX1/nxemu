// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/renderer/command/performance/performance.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "yuzu_common/logging/formatter.h"

void PerformanceCommand::Dump([[maybe_unused]] const CommandListProcessor & processor, std::string & string)
{
    string += fmt::format("PerformanceCommand\n\tstate {}\n", static_cast<uint32_t>(state));
}

void PerformanceCommand::Process(const CommandListProcessor & processor)
{
    const uint32_t elapsed{static_cast<uint32_t>(processor.host->GlobalTimeUs() - processor.start_time - processor.current_processing_time)};
    if (state == PerformanceState::Start)
    {
        *processor.WorkbufferAt<uint32_t>(entry_start_time) = elapsed;
    }
    else if (state == PerformanceState::Stop)
    {
        *processor.WorkbufferAt<uint32_t>(entry_processed_time) = elapsed;
        (*processor.WorkbufferAt<uint32_t>(header_entry_count))++;
    }
}

bool PerformanceCommand::Verify(const CommandListProcessor & processor)
{
    return true;
}
