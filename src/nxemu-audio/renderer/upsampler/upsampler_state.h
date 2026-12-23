// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::Renderer
{
struct UpsamplerState
{
    static constexpr u16 HistorySize = 20;

    Common::FixedPoint<16, 16> ratio; // Output rate over input rate, e.g. 48000/32000 = 1.5
    std::array<Common::FixedPoint<24, 8>, HistorySize> history;
    u16 window_size;
    u16 history_output_index;
    u16 history_input_index;
    u16 history_start_index; // Always 0
    u16 history_end_index;   // Always HistorySize
    bool initialized;
    u8 sample_index; // e.g. 0-2 for 16K -> 48K
};

} // namespace AudioCore::Renderer
