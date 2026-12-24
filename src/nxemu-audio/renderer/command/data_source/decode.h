// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/common/wave_buffer.h"
#include "nxemu-audio/renderer/voice/voice_state.h"
#include <nxemu-module-spec/cpu.h>

struct DecodeFromWaveBuffersArgs
{
    SampleFormat sample_format;
    std::span<int32_t> output;
    VoiceState * voice_state;
    std::span<WaveBufferVersion2> wave_buffers;
    int8_t channel;
    int8_t channel_count;
    SrcQuality src_quality;
    float pitch;
    uint32_t source_sample_rate;
    uint32_t target_sample_rate;
    uint32_t sample_count;
    CpuAddr data_address;
    uint64_t data_size;
    bool IsVoicePlayedSampleCountResetAtLoopPointSupported;
    bool IsVoicePitchAndSrcSkippedSupported;
};

struct DecodeArg
{
    CpuAddr buffer;
    uint64_t buffer_size;
    uint32_t start_offset;
    uint32_t end_offset;
    int8_t channel_count;
    std::array<int16_t, 16> coefficients;
    VoiceState::AdpcmContext * adpcm_context;
    int8_t target_channel;
    uint32_t offset;
    uint32_t samples_to_read;
};

void DecodeFromWaveBuffers(IMemory & memory, const DecodeFromWaveBuffersArgs & args);
