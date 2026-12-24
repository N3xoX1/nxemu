// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/common/wave_buffer.h"
#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct AdpcmDataSourceVersion1Command : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    SrcQuality src_quality;
    int16_t output_index;
    uint16_t flags;
    uint32_t sample_rate;
    float pitch;
    std::array<WaveBufferVersion2, MaxWaveBuffers> wave_buffers;
    WorkbufferOffset voice_state{NoWorkbufferOffset}; // Written back to the game after each call
    CpuAddr data_address;
    uint64_t data_size;
};

struct AdpcmDataSourceVersion2Command : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    SrcQuality src_quality;
    int16_t output_index;
    uint16_t flags;
    uint32_t sample_rate;
    float pitch;
    int8_t channel_index;
    int8_t channel_count;
    std::array<WaveBufferVersion2, MaxWaveBuffers> wave_buffers;
    WorkbufferOffset voice_state{NoWorkbufferOffset}; // Written back to the game after each call
    CpuAddr data_address;
    uint64_t data_size;
};
