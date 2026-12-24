// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

#include "nxemu-audio/renderer/fixed_point.h"

struct UpsamplerState
{
    static constexpr uint16_t HistorySize = 20;

    Common::FixedPoint<16, 16> ratio; // Output rate over input rate, e.g. 48000/32000 = 1.5
    std::array<Common::FixedPoint<24, 8>, HistorySize> history;
    uint16_t window_size;
    uint16_t history_output_index;
    uint16_t history_input_index;
    uint16_t history_start_index; // Always 0
    uint16_t history_end_index;   // Always HistorySize
    bool initialized;
    uint8_t sample_index; // e.g. 0-2 for 16K -> 48K
};
