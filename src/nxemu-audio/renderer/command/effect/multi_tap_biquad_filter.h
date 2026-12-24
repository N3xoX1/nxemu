// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/effect/biquad_filter.h"
#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct MultiTapBiquadFilterCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    int16_t input;
    int16_t output;
    std::array<BiquadFilterParameter, MaxBiquadFilters> biquads;
    std::array<BiquadFilterParameter2, MaxBiquadFilters> biquads_float; // REV15+
    std::array<WorkbufferOffset, MaxBiquadFilters> states;
    std::array<bool, MaxBiquadFilters> needs_init;
    uint8_t filter_tap_count;
    bool use_float_coefficients; // REV15+
};
