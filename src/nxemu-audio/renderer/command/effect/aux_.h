// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct AuxInfoDsp
{
    /* 0x00 */ uint32_t read_offset;
    /* 0x04 */ uint32_t write_offset;
    /* 0x08 */ uint32_t lost_sample_count;
    /* 0x0C */ uint32_t total_sample_count;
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
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    int16_t input;
    int16_t output;
    CpuAddr send_buffer_info;
    CpuAddr return_buffer_info;
    CpuAddr send_buffer;
    CpuAddr return_buffer;
    uint32_t count_max;
    uint32_t write_offset; // Used for both reading and writing
    uint32_t update_count;
    bool effect_enabled;
};
