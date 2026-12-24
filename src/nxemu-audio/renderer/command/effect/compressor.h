// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct CompressorParameterVersion2
{
    /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
    /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
    /* 0x0C */ int16_t channel_count_max;
    /* 0x0E */ int16_t channel_count;
    /* 0x10 */ int32_t sample_rate;
    /* 0x14 */ float threshold;
    /* 0x18 */ float compressor_ratio;
    /* 0x1C */ int32_t attack_time;
    /* 0x20 */ int32_t release_time;
    /* 0x24 */ float input_coefficient;
    /* 0x28 */ float attack_coefficient;
    /* 0x2C */ float release_coefficient;
    /* 0x30 */ float out_gain;
    /* 0x34 */ EffectParameterState state;
    /* 0x35 */ bool makeup_gain_enabled;
};

struct CompressorState
{
    float input_mean_square;
    float gain_target;
    float gain;
    float knee_factor;
    float knee_start;
    float knee_end;
    float gain_coefficient;
    float makeup_gain;
    float output_gain;
    char reserved[0x1C];
};

struct CompressorCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    CompressorParameterVersion2 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    bool effect_enabled;
};
