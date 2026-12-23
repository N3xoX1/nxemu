// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "nxemu-audio/renderer/command/effect/biquad_filter.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

class CommandListProcessor;

struct MultiTapBiquadFilterCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    s16 input;
    s16 output;
    std::array<BiquadFilterParameter, MaxBiquadFilters> biquads;
    std::array<BiquadFilterParameter2, MaxBiquadFilters> biquads_float; // REV15+
    std::array<WorkbufferOffset, MaxBiquadFilters> states;
    std::array<bool, MaxBiquadFilters> needs_init;
    u8 filter_tap_count;
    bool use_float_coefficients; // REV15+
};
