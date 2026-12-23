// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

class CommandListProcessor;

struct MixRampGroupedCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    u8 precision;
    u32 buffer_count;
    std::array<s16, MaxMixBuffers> inputs;
    std::array<s16, MaxMixBuffers> outputs;
    std::array<f32, MaxMixBuffers> prev_volumes;
    std::array<f32, MaxMixBuffers> volumes;
    WorkbufferOffset previous_samples{NoWorkbufferOffset}; // For depopping
};
