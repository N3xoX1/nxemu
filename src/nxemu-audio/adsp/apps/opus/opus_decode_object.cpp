// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/adsp/apps/opus/opus_decode_object.h"
#include "common/asserts.h"

namespace
{
bool IsValidChannelCount(uint32_t channel_count)
{
    return channel_count == 1 || channel_count == 2;
}
} // namespace

uint32_t OpusDecodeObject::GetWorkBufferSize(uint32_t channel_count)
{
    if (!IsValidChannelCount(channel_count))
    {
        return 0;
    }
    return static_cast<uint32_t>(sizeof(OpusDecodeObject)) + opus_decoder_get_size(channel_count);
}

OpusDecodeObject & OpusDecodeObject::Initialize(uint64_t buffer, uint64_t buffer2)
{
    OpusDecodeObject * new_decoder = reinterpret_cast<OpusDecodeObject *>(buffer);
    OpusDecodeObject * comparison = reinterpret_cast<OpusDecodeObject *>(buffer2);

    if (new_decoder->magic == DecodeObjectMagic)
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

int32_t OpusDecodeObject::InitializeDecoder(uint32_t sample_rate, uint32_t channel_count)
{
    if (!state_valid)
    {
        return OPUS_INVALID_STATE;
    }

    if (initialized)
    {
        return OPUS_OK;
    }

    // libopus keeps its decoder struct opaque and the game gives no allocation, so the decoder
    // lives in the work buffer right after this object; GetWorkBufferSize reserves the room.
    decoder = (LibOpusDecoder *)(this + 1);
    int32_t ret = opus_decoder_init(decoder, sample_rate, channel_count);
    if (ret == OPUS_OK)
    {
        magic = DecodeObjectMagic;
        initialized = true;
        state_valid = true;
        self = this;
        final_range = 0;
    }
    return ret;
}

int32_t OpusDecodeObject::Shutdown()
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

int32_t OpusDecodeObject::ResetDecoder()
{
    return opus_decoder_ctl(decoder, OPUS_RESET_STATE);
}

int32_t OpusDecodeObject::Decode(uint32_t & out_sample_count, uint64_t output_data, uint64_t output_data_size, uint64_t input_data, uint64_t input_data_size)
{
    ASSERT(initialized);
    out_sample_count = 0;

    if (!state_valid)
    {
        return OPUS_INVALID_STATE;
    }

    int32_t ret_code_or_samples = opus_decode(decoder, reinterpret_cast<const uint8_t *>(input_data), static_cast<opus_int32>(input_data_size), reinterpret_cast<opus_int16 *>(output_data), static_cast<opus_int32>(output_data_size), 0);

    if (ret_code_or_samples < OPUS_OK)
    {
        return ret_code_or_samples;
    }

    out_sample_count = ret_code_or_samples;
    return opus_decoder_ctl(decoder, OPUS_GET_FINAL_RANGE_REQUEST, &final_range);
}
