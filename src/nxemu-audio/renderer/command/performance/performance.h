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

enum class PerformanceState
{
    Invalid,
    Start,
    Stop,
};

struct PerformanceCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    PerformanceState state;
    WorkbufferOffset entry_start_time{NoWorkbufferOffset};
    WorkbufferOffset entry_processed_time{NoWorkbufferOffset};
    WorkbufferOffset header_entry_count{NoWorkbufferOffset};
};

} // namespace AudioCore::Renderer
