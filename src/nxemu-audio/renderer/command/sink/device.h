// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct DeviceSinkCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    char name[0x100];
    int32_t session_id;                                 // Unused
    WorkbufferOffset sample_buffer{NoWorkbufferOffset}; // int32_t samples
    uint64_t sample_buffer_count;
    uint32_t input_count;
    std::array<int16_t, MaxChannels> inputs;
};
