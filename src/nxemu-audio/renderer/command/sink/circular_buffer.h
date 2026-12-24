// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct CircularBufferSinkCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    uint32_t input_count;
    std::array<int16_t, MaxChannels> inputs;
    CpuAddr address;
    uint32_t size;
    uint32_t pos;
};
