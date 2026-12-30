// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"

class CommandListProcessor;

struct DelayParameterVersion1
{
    /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
    /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
    /* 0x0C */ uint16_t channel_count_max;
    /* 0x0E */ uint16_t channel_count;
    /* 0x10 */ uint32_t delay_time_max;
    /* 0x14 */ uint32_t delay_time;
    /* 0x18 */ Common::FixedPoint<18, 14> sample_rate;
    /* 0x1C */ Common::FixedPoint<18, 14> in_gain;
    /* 0x20 */ Common::FixedPoint<18, 14> feedback_gain;
    /* 0x24 */ Common::FixedPoint<18, 14> wet_gain;
    /* 0x28 */ Common::FixedPoint<18, 14> dry_gain;
    /* 0x2C */ Common::FixedPoint<18, 14> channel_spread;
    /* 0x30 */ Common::FixedPoint<18, 14> lowpass_amount;
    /* 0x34 */ EffectParameterState state;
};

struct DelayLine
{
    Common::FixedPoint<50, 14> Read() const
    {
        return buffer[buffer_pos];
    }

    void Write(const Common::FixedPoint<50, 14> value)
    {
        buffer[buffer_pos] = value;
        const uint32_t next = buffer_pos + 1;
        buffer_pos = next < buffer.size() ? next : 0;
    }

    int32_t sample_count_max{};
    int32_t sample_count{};
    std::vector<Common::FixedPoint<50, 14>> buffer{};
    uint32_t buffer_pos{};
    Common::FixedPoint<18, 14> decay_rate{};
};

struct DelayState
{
    /* 0x000 */ std::array<int32_t, 8> unk_000;
    /* 0x020 */ std::array<DelayLine, MaxChannels> delay_lines;
    /* 0x0B0 */ Common::FixedPoint<18, 14> feedback_gain;
    /* 0x0B4 */ Common::FixedPoint<18, 14> delay_feedback_gain;
    /* 0x0B8 */ Common::FixedPoint<18, 14> delay_feedback_cross_gain;
    /* 0x0BC */ Common::FixedPoint<18, 14> lowpass_gain;
    /* 0x0C0 */ Common::FixedPoint<18, 14> lowpass_feedback_gain;
    /* 0x0C4 */ std::array<Common::FixedPoint<50, 14>, MaxChannels> lowpass_z;
};

struct DelayCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    DelayParameterVersion1 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer; // Unused
    bool effect_enabled;
};
