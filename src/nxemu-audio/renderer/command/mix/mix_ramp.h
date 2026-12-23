// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

class CommandListProcessor;

struct MixRampCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    u8 precision;
    s16 input_index;
    s16 output_index;
    f32 prev_volume;
    f32 volume;
    WorkbufferOffset previous_sample{NoWorkbufferOffset}; // For depopping
};

// Returns the last gained sample, for depopping.
template <size_t Q>
s32 ApplyMixRamp(std::span<s32> output, std::span<const s32> input, f32 volume_, f32 ramp_, u32 sample_count);
