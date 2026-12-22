// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/common/wave_buffer.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

struct AdpcmDataSourceVersion1Command : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    SrcQuality src_quality;
    s16 output_index;
    u16 flags;
    u32 sample_rate;
    f32 pitch;
    std::array<WaveBufferVersion2, MaxWaveBuffers> wave_buffers;
    WorkbufferOffset voice_state{NoWorkbufferOffset}; // Written back to the game after each call
    CpuAddr data_address;
    u64 data_size;
};

struct AdpcmDataSourceVersion2Command : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    SrcQuality src_quality;
    s16 output_index;
    u16 flags;
    u32 sample_rate;
    f32 pitch;
    s8 channel_index;
    s8 channel_count;
    std::array<WaveBufferVersion2, MaxWaveBuffers> wave_buffers;
    WorkbufferOffset voice_state{NoWorkbufferOffset}; // Written back to the game after each call
    CpuAddr data_address;
    u64 data_size;
};

} // namespace AudioCore::Renderer
