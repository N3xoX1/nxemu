// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct MixRampCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    uint8_t precision;
    int16_t input_index;
    int16_t output_index;
    float prev_volume;
    float volume;
    WorkbufferOffset previous_sample{NoWorkbufferOffset}; // For depopping
};

// Returns the last gained sample, for depopping.
template <uint32_t Q>
int32_t ApplyMixRamp(std::span<int32_t> output, std::span<const int32_t> input, float volume_, float ramp_, uint32_t sample_count);
