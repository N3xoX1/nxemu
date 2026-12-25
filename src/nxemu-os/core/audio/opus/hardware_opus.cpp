// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <opus.h>

#include "core/audio/audio_core.h"
#include "nxemu-audio/common/common.h"
#include "core/audio/opus/hardware_opus.h"
#include "core/core.h"
#include "yuzu_common/assert_format.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore::OpusDecoder {
namespace {
using namespace Service::Audio;

static constexpr Result ResultCodeFromLibOpusErrorCode(uint64_t error_code) {
    int32_t error{static_cast<int32_t>(error_code)};
    ASSERT(error <= OPUS_OK);
    switch (error) {
    case OPUS_ALLOC_FAIL:
        R_THROW(ResultLibOpusAllocFail);
    case OPUS_INVALID_STATE:
        R_THROW(ResultLibOpusInvalidState);
    case OPUS_UNIMPLEMENTED:
        R_THROW(ResultLibOpusUnimplemented);
    case OPUS_INVALID_PACKET:
        R_THROW(ResultLibOpusInvalidPacket);
    case OPUS_INTERNAL_ERROR:
        R_THROW(ResultLibOpusInternalError);
    case OPUS_BUFFER_TOO_SMALL:
        R_THROW(ResultBufferTooSmall);
    case OPUS_BAD_ARG:
        R_THROW(ResultLibOpusBadArg);
    case OPUS_OK:
        R_RETURN(ResultSuccess);
    }
    UNREACHABLE();
}

Result ResultOf(const AudioOpusResult& result) {
    if (!result.dspResponded) {
        R_THROW(ResultInvalidOpusDSPReturnCode);
    }
    R_RETURN(ResultCodeFromLibOpusErrorCode(static_cast<uint64_t>(static_cast<int64_t>(result.error))));
}

} // namespace

HardwareOpus::HardwareOpus(Core::System& system_)
    : system{system_}, opus{system.AudioCore().Audio().Opus()} {}

uint32_t HardwareOpus::GetWorkBufferSize(uint32_t channel) {
    if (!opus.IsRunning()) {
        return 0;
    }
    return opus.WorkBufferSize(channel);
}

uint32_t HardwareOpus::GetWorkBufferSizeForMultiStream(uint32_t total_stream_count, uint32_t stereo_stream_count) {
    return opus.WorkBufferSizeForMultiStream(total_stream_count, stereo_stream_count);
}

Result HardwareOpus::InitializeDecodeObject(uint32_t sample_rate, uint32_t channel_count, void* buffer,
                                            uint64_t buffer_size) {
    R_RETURN(ResultOf(opus.InitializeDecodeObject(sample_rate, channel_count, buffer, buffer_size)));
}

Result HardwareOpus::InitializeMultiStreamDecodeObject(uint32_t sample_rate, uint32_t channel_count,
                                                       uint32_t total_stream_count,
                                                       uint32_t stereo_stream_count,
                                                       const void* mappings, void* buffer,
                                                       uint64_t buffer_size) {
    ASSERT(channel_count <= MaxChannels);
    R_RETURN(ResultOf(opus.InitializeMultiStreamDecodeObject(
        sample_rate, channel_count, total_stream_count, stereo_stream_count,
        static_cast<const uint8_t*>(mappings), buffer, buffer_size)));
}

Result HardwareOpus::ShutdownDecodeObject(void* buffer, uint64_t buffer_size) {
    const AudioOpusResult result{opus.ShutdownDecodeObject(buffer, buffer_size)};
    ASSERT_MSG(result.dspResponded, "OpusDecoder did not confirm the shutdown");
    R_RETURN(ResultCodeFromLibOpusErrorCode(static_cast<uint64_t>(static_cast<int64_t>(result.error))));
}

Result HardwareOpus::ShutdownMultiStreamDecodeObject(void* buffer, uint64_t buffer_size) {
    const AudioOpusResult result{opus.ShutdownMultiStreamDecodeObject(buffer, buffer_size)};
    ASSERT_MSG(result.dspResponded, "OpusDecoder did not confirm the shutdown");
    R_RETURN(ResultCodeFromLibOpusErrorCode(static_cast<uint64_t>(static_cast<int64_t>(result.error))));
}

Result HardwareOpus::DecodeInterleaved(uint32_t& out_sample_count, void* output_data,
                                       uint64_t output_data_size, uint32_t channel_count, void* input_data,
                                       uint64_t input_data_size, void* buffer, uint64_t& out_time_taken,
                                       bool reset) {
    const AudioOpusResult result{opus.DecodeInterleaved(output_data, output_data_size, input_data,
                                                        input_data_size, buffer, reset)};
    if (result.dspResponded && result.error == OPUS_OK) {
        out_sample_count = result.sampleCount;
        out_time_taken = 1000 * result.timeTakenUs;
    }
    R_RETURN(ResultOf(result));
}

Result HardwareOpus::DecodeInterleavedForMultiStream(uint32_t& out_sample_count, void* output_data,
                                                     uint64_t output_data_size, uint32_t channel_count,
                                                     void* input_data, uint64_t input_data_size,
                                                     void* buffer, uint64_t& out_time_taken,
                                                     bool reset) {
    const AudioOpusResult result{opus.DecodeInterleavedForMultiStream(
        output_data, output_data_size, input_data, input_data_size, buffer, reset)};
    if (result.dspResponded && result.error == OPUS_OK) {
        out_sample_count = result.sampleCount;
        out_time_taken = 1000 * result.timeTakenUs;
    }
    R_RETURN(ResultOf(result));
}

Result HardwareOpus::MapMemory(void* buffer, uint64_t buffer_size) {
    R_UNLESS(opus.MapMemory(buffer, buffer_size), ResultInvalidOpusDSPReturnCode);
    R_SUCCEED();
}

Result HardwareOpus::UnmapMemory(void* buffer, uint64_t buffer_size) {
    R_UNLESS(opus.UnmapMemory(buffer, buffer_size), ResultInvalidOpusDSPReturnCode);
    R_SUCCEED();
}

} // namespace AudioCore::OpusDecoder
