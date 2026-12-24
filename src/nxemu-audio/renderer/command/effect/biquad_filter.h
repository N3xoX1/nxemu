// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/voice/voice_state.h"

class CommandListProcessor;

struct BiquadFilterParameter
{
    /* 0x00 */ bool enabled;
    /* 0x02 */ std::array<int16_t, 3> b;
    /* 0x08 */ std::array<int16_t, 2> a;
};
static_assert(sizeof(BiquadFilterParameter) == 0xC, "BiquadFilterParameter has the wrong size!");

struct BiquadFilterParameter2
{
    /* 0x00 */ bool enabled;
    /* 0x01 */ uint8_t reserved1;
    /* 0x02 */ uint8_t reserved2;
    /* 0x03 */ uint8_t reserved3;
    /* 0x04 */ std::array<float, 3> numerator;   // b0, b1, b2
    /* 0x10 */ std::array<float, 2> denominator; // a1, a2 (a0 = 1)
};
static_assert(sizeof(BiquadFilterParameter2) == 0x18, "BiquadFilterParameter2 has the wrong size!");

struct BiquadFilterCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    int16_t input;
    int16_t output;
    BiquadFilterParameter biquad;
    BiquadFilterParameter2 biquad_float; // REV15+
    WorkbufferOffset state{NoWorkbufferOffset};
    bool needs_init;
    bool use_float_processing;
    bool use_float_coefficients; // REV15+
};

void ApplyBiquadFilterFloat(std::span<int32_t> output, std::span<const int32_t> input, std::array<int16_t, 3> & b, std::array<int16_t, 2> & a, VoiceState::BiquadFilterState & state, const uint32_t sample_count);

void ApplyBiquadFilterFloat2(std::span<int32_t> output, std::span<const int32_t> input, std::array<float, 3> & b, std::array<float, 2> & a, VoiceState::BiquadFilterState & state, const uint32_t sample_count);
