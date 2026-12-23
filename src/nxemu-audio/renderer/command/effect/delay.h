// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <vector>

#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

struct DelayParameterVersion1
{
    /* 0x00 */ std::array<s8, MaxChannels> inputs;
    /* 0x06 */ std::array<s8, MaxChannels> outputs;
    /* 0x0C */ u16 channel_count_max;
    /* 0x0E */ u16 channel_count;
    /* 0x10 */ u32 delay_time_max;
    /* 0x14 */ u32 delay_time;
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
        buffer_pos = static_cast<u32>((buffer_pos + 1) % buffer.size());
    }

    s32 sample_count_max{};
    s32 sample_count{};
    std::vector<Common::FixedPoint<50, 14>> buffer{};
    u32 buffer_pos{};
    Common::FixedPoint<18, 14> decay_rate{};
};

struct DelayState
{
    /* 0x000 */ std::array<s32, 8> unk_000;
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
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    std::array<s16, MaxChannels> inputs;
    std::array<s16, MaxChannels> outputs;
    DelayParameterVersion1 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer; // Unused
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
