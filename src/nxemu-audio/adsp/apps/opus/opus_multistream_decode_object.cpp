// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/adsp/apps/opus/opus_multistream_decode_object.h"
#include "common/asserts.h"

namespace
{
bool IsValidChannelCount(uint32_t channel_count)
{
    return channel_count == 1 || channel_count == 2;
}

bool IsValidStreamCounts(uint32_t total_stream_count, uint32_t stereo_stream_count)
{
    return total_stream_count > 0 && static_cast<int32_t>(stereo_stream_count) >= 0 && stereo_stream_count <= total_stream_count && IsValidChannelCount(total_stream_count);
}
} // namespace

uint32_t OpusMultiStreamDecodeObject::GetWorkBufferSize(uint32_t total_stream_count, uint32_t stereo_stream_count)
{
    if (IsValidStreamCounts(total_stream_count, stereo_stream_count))
    {
        return static_cast<uint32_t>(sizeof(OpusMultiStreamDecodeObject)) + opus_multistream_decoder_get_size(total_stream_count, stereo_stream_count);
    }
    return 0;
}

OpusMultiStreamDecodeObject & OpusMultiStreamDecodeObject::Initialize(uint64_t buffer, uint64_t buffer2)
{
    OpusMultiStreamDecodeObject * new_decoder = reinterpret_cast<OpusMultiStreamDecodeObject *>(buffer);
    OpusMultiStreamDecodeObject * comparison = reinterpret_cast<OpusMultiStreamDecodeObject *>(buffer2);

    if (new_decoder->magic == DecodeMultiStreamObjectMagic)
    {
        if (!new_decoder->initialized || (new_decoder->initialized && new_decoder->self == comparison))
        {
            new_decoder->state_valid = true;
        }
    }
    else
    {
        new_decoder->initialized = false;
        new_decoder->state_valid = true;
    }
    return *new_decoder;
}

int32_t OpusMultiStreamDecodeObject::InitializeDecoder(uint32_t sample_rate, uint32_t total_stream_count, uint32_t channel_count, uint32_t stereo_stream_count, uint8_t * mappings)
{
    if (!state_valid)
    {
        return OPUS_INVALID_STATE;
    }

    if (initialized)
    {
        return OPUS_OK;
    }

    // The decoder lives in the work buffer right after this object; GetWorkBufferSize makes room.
    decoder = (LibOpusMSDecoder *)(this + 1);
    int32_t ret = opus_multistream_decoder_init(decoder, sample_rate, channel_count, total_stream_count, stereo_stream_count, mappings);
    if (ret == OPUS_OK)
    {
        magic = DecodeMultiStreamObjectMagic;
        initialized = true;
        state_valid = true;
        self = this;
        final_range = 0;
    }
    return ret;
}

int32_t OpusMultiStreamDecodeObject::Shutdown()
{
    if (!state_valid)
    {
        return OPUS_INVALID_STATE;
    }

    if (initialized)
    {
        magic = 0x0;
        initialized = false;
        state_valid = false;
        self = nullptr;
        final_range = 0;
        decoder = nullptr;
    }
    return OPUS_OK;
}

int32_t OpusMultiStreamDecodeObject::ResetDecoder()
{
    return opus_multistream_decoder_ctl(decoder, OPUS_RESET_STATE);
}

int32_t OpusMultiStreamDecodeObject::Decode(uint32_t & out_sample_count, uint64_t output_data, uint64_t output_data_size, uint64_t input_data, uint64_t input_data_size)
{
    ASSERT(initialized);
    out_sample_count = 0;

    if (!state_valid)
    {
        return OPUS_INVALID_STATE;
    }

    int32_t ret_code_or_samples = opus_multistream_decode(decoder, reinterpret_cast<const uint8_t *>(input_data), static_cast<opus_int32>(input_data_size), reinterpret_cast<opus_int16 *>(output_data), static_cast<opus_int32>(output_data_size), 0);

    if (ret_code_or_samples < OPUS_OK)
    {
        return ret_code_or_samples;
    }

    out_sample_count = ret_code_or_samples;
    return opus_multistream_decoder_ctl(decoder, OPUS_GET_FINAL_RANGE_REQUEST, &final_range);
}
