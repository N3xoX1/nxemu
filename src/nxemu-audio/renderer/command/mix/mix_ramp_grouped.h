// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct MixRampGroupedCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    uint8_t precision;
    uint32_t buffer_count;
    std::array<int16_t, MaxMixBuffers> inputs;
    std::array<int16_t, MaxMixBuffers> outputs;
    std::array<float, MaxMixBuffers> prev_volumes;
    std::array<float, MaxMixBuffers> volumes;
    WorkbufferOffset previous_samples{NoWorkbufferOffset}; // For depopping
};
