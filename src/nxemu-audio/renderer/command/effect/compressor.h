// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

struct CompressorParameterVersion2
{
    /* 0x00 */ std::array<s8, MaxChannels> inputs;
    /* 0x06 */ std::array<s8, MaxChannels> outputs;
    /* 0x0C */ s16 channel_count_max;
    /* 0x0E */ s16 channel_count;
    /* 0x10 */ s32 sample_rate;
    /* 0x14 */ f32 threshold;
    /* 0x18 */ f32 compressor_ratio;
    /* 0x1C */ s32 attack_time;
    /* 0x20 */ s32 release_time;
    /* 0x24 */ f32 unk_24;
    /* 0x28 */ f32 unk_28;
    /* 0x2C */ f32 unk_2C;
    /* 0x30 */ f32 out_gain;
    /* 0x34 */ EffectParameterState state;
    /* 0x35 */ bool makeup_gain_enabled;
};

struct CompressorState
{
    f32 unk_00;
    f32 unk_04;
    f32 unk_08;
    f32 unk_0C;
    f32 unk_10;
    f32 unk_14;
    f32 unk_18;
    f32 makeup_gain;
    f32 unk_20;
    char unk_24[0x1C];
};

struct CompressorCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    std::array<s16, MaxChannels> inputs;
    std::array<s16, MaxChannels> outputs;
    CompressorParameterVersion2 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer; // Unused
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
