// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

// Adds each mix buffer's last output sample to the depop buffer.
struct DepopPrepareCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxMixBuffers> inputs; // Depop buffer offset of each mix buffer
    WorkbufferOffset previous_samples{NoWorkbufferOffset};
    uint32_t buffer_count;
    WorkbufferOffset depop_buffer{NoWorkbufferOffset};
};
