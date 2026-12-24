// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"

class CommandListProcessor;

enum class LightLimiterProcessingMode : uint8_t
{
    Mode0,
    Mode1,
};

struct LightLimiterParameterVersion2
{
    /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
    /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
    /* 0x0C */ uint16_t channel_count_max;
    /* 0x0E */ uint16_t channel_count;
    /* 0x10 */ uint32_t sample_rate;
    /* 0x14 */ int32_t look_ahead_time_max;
    /* 0x18 */ int32_t attack_time;
    /* 0x1C */ int32_t release_time;
    /* 0x20 */ int32_t look_ahead_time;
    /* 0x24 */ float attack_coeff;
    /* 0x28 */ float release_coeff;
    /* 0x2C */ float threshold;
    /* 0x30 */ float input_gain;
    /* 0x34 */ float output_gain;
    /* 0x38 */ int32_t look_ahead_samples_min;
    /* 0x3C */ int32_t look_ahead_samples_max;
    /* 0x40 */ EffectParameterState state;
    /* 0x41 */ bool statistics_enabled;
    /* 0x42 */ bool statistics_reset_required;
    /* 0x43 */ LightLimiterProcessingMode processing_mode;
};
static_assert(offsetof(LightLimiterParameterVersion2, processing_mode) == 0x43);

struct LightLimiterState
{
    std::array<Common::FixedPoint<49, 15>, MaxChannels> samples_average;
    std::array<Common::FixedPoint<49, 15>, MaxChannels> compression_gain;
    std::array<int32_t, MaxChannels> look_ahead_sample_offsets;
    std::array<std::vector<Common::FixedPoint<49, 15>>, MaxChannels> look_ahead_sample_buffers;
};

struct LightLimiterStatistics
{
    /* 0x00 */ std::array<float, MaxChannels> channel_max_sample;
    /* 0x18 */ std::array<float, MaxChannels> channel_compression_gain_min;
};
static_assert(sizeof(LightLimiterStatistics) == 0x30, "LightLimiterStatistics has the wrong size!");

struct LightLimiterVersion1Command : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    LightLimiterParameterVersion2 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer; // Unused
    bool effect_enabled;
};

struct LightLimiterVersion2Command : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    LightLimiterParameterVersion2 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer;                                // Unused
    WorkbufferOffset result_state{NoWorkbufferOffset}; // Sent back to the sysmodule
    bool effect_enabled;
};
