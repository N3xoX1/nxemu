// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <type_traits>

#include <opus_multistream.h>

using LibOpusMSDecoder = ::OpusMSDecoder;
static constexpr uint32_t DecodeMultiStreamObjectMagic = 0xDEADBEEF;

class OpusMultiStreamDecodeObject
{
public:
    static uint32_t GetWorkBufferSize(uint32_t total_stream_count, uint32_t stereo_stream_count);
    static OpusMultiStreamDecodeObject & Initialize(uint64_t buffer, uint64_t buffer2);

    int32_t InitializeDecoder(uint32_t sample_rate, uint32_t total_stream_count, uint32_t channel_count, uint32_t stereo_stream_count, uint8_t * mappings);
    int32_t Shutdown();
    int32_t ResetDecoder();
    int32_t Decode(uint32_t & out_sample_count, uint64_t output_data, uint64_t output_data_size, uint64_t input_data, uint64_t input_data_size);
    uint32_t GetFinalRange() const noexcept
    {
        return final_range;
    }

private:
    uint32_t magic;
    bool initialized;
    bool state_valid;
    OpusMultiStreamDecodeObject * self;
    uint32_t final_range;
    LibOpusMSDecoder * decoder;
};
static_assert(std::is_trivially_constructible_v<OpusMultiStreamDecodeObject>);
