// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

struct AuxInfoDsp
{
    /* 0x00 */ u32 read_offset;
    /* 0x04 */ u32 write_offset;
    /* 0x08 */ u32 lost_sample_count;
    /* 0x0C */ u32 total_sample_count;
    /* 0x10 */ char unk10[0x30];
};
static_assert(sizeof(AuxInfoDsp) == 0x40, "AuxInfoDsp has the wrong size!");

struct AuxBufferInfo
{
    /* 0x00 */ AuxInfoDsp cpu_info;
    /* 0x40 */ AuxInfoDsp dsp_info;
};
static_assert(sizeof(AuxBufferInfo) == 0x80, "AuxBufferInfo has the wrong size!");

struct AuxCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    s16 input;
    s16 output;
    CpuAddr send_buffer_info;
    CpuAddr return_buffer_info;
    CpuAddr send_buffer;
    CpuAddr return_buffer;
    u32 count_max;
    u32 write_offset; // Used for both reading and writing
    u32 update_count;
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
