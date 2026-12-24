// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct UpsampleCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    WorkbufferOffset samples_buffer{NoWorkbufferOffset};
    WorkbufferOffset inputs{NoWorkbufferOffset};
    uint32_t buffer_count;
    uint32_t unk_20; // Unused
    uint32_t source_sample_count;
    uint32_t source_sample_rate;
    WorkbufferOffset upsampler_info{NoWorkbufferOffset};
};
