// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nxemu-module-spec/audio.h>

#include "core/hle/service/audio/errors.h"

namespace Core {
class System;
}

namespace AudioCore::OpusDecoder {
class HardwareOpus {
public:
    HardwareOpus(Core::System& system);

    uint32_t GetWorkBufferSize(uint32_t channel);
    uint32_t GetWorkBufferSizeForMultiStream(uint32_t total_stream_count, uint32_t stereo_stream_count);

    Result InitializeDecodeObject(uint32_t sample_rate, uint32_t channel_count, void* buffer,
                                  uint64_t buffer_size);
    Result InitializeMultiStreamDecodeObject(uint32_t sample_rate, uint32_t channel_count,
                                             uint32_t totaL_stream_count, uint32_t stereo_stream_count,
                                             const void* mappings, void* buffer, uint64_t buffer_size);
    Result ShutdownDecodeObject(void* buffer, uint64_t buffer_size);
    Result ShutdownMultiStreamDecodeObject(void* buffer, uint64_t buffer_size);
    Result DecodeInterleaved(uint32_t& out_sample_count, void* output_data, uint64_t output_data_size,
                             uint32_t channel_count, void* input_data, uint64_t input_data_size, void* buffer,
                             uint64_t& out_time_taken, bool reset);
    Result DecodeInterleavedForMultiStream(uint32_t& out_sample_count, void* output_data,
                                           uint64_t output_data_size, uint32_t channel_count,
                                           void* input_data, uint64_t input_data_size, void* buffer,
                                           uint64_t& out_time_taken, bool reset);
    Result MapMemory(void* buffer, uint64_t buffer_size);
    Result UnmapMemory(void* buffer, uint64_t buffer_size);

private:
    Core::System& system;
    IAudioOpus& opus;
};
} // namespace AudioCore::OpusDecoder
