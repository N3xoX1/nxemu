// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstdint>

#include "common/thread.h"
#include "nxemu-audio/adsp/apps/opus/opus_decode_object.h"
#include "nxemu-audio/adsp/apps/opus/opus_decoder.h"
#include "nxemu-audio/adsp/apps/opus/opus_multistream_decode_object.h"
#include "nxemu-audio/adsp/apps/opus/shared_memory.h"
#include "nxemu-audio/common/common.h"
#include "yuzu_common/assert_format.h"
#include "yuzu_common/logging/log.h"

namespace
{
constexpr uint32_t OpusStreamCountMax = 255;

bool IsValidChannelCount(uint32_t channel_count)
{
    return channel_count == 1 || channel_count == 2;
}

bool IsValidMultiStreamChannelCount(uint32_t channel_count)
{
    return channel_count <= OpusStreamCountMax;
}

bool IsValidMultiStreamStreamCounts(int32_t total_stream_count, int32_t stereo_stream_count)
{
    return IsValidMultiStreamChannelCount(total_stream_count) && total_stream_count > 0 && stereo_stream_count >= 0 && stereo_stream_count <= total_stream_count;
}
} // namespace

AdspOpusDecoder::AdspOpusDecoder(IAudioHost & host_) :
    host{host_}
{
    init_thread = std::jthread([this](std::stop_token stop_token) { Init(stop_token); });
}

AdspOpusDecoder::~AdspOpusDecoder()
{
    if (!running)
    {
        init_thread.request_stop();
        return;
    }

    Send(MailboxDirection::DSP, Message::Shutdown);
    uint32_t msg = Receive(MailboxDirection::Host);
    ASSERT_MSG(msg == Message::ShutdownOK, "Expected Opus shutdown code {}, got {}", Message::ShutdownOK, msg);
    main_thread.request_stop();
    main_thread.join();
    running = false;
}

void AdspOpusDecoder::Send(MailboxDirection dir, uint32_t message)
{
    mailbox.Send(dir, std::move(message));
}

uint32_t AdspOpusDecoder::Receive(MailboxDirection dir, std::stop_token stop_token)
{
    return mailbox.Receive(dir, stop_token);
}

void AdspOpusDecoder::Init(std::stop_token stop_token)
{
    Common::SetCurrentThreadName("DSP_OpusDecoder_Init");

    if (Receive(MailboxDirection::DSP, stop_token) != Message::Start)
    {
        LOG_ERROR(Service_Audio, "DSP OpusDecoder failed to receive Start message. Opus initialization failed.");
        return;
    }
    main_thread = std::jthread([this](std::stop_token st) { Main(st); });
    running = true;
    Send(MailboxDirection::Host, Message::StartOK);
}

void AdspOpusDecoder::Main(std::stop_token stop_token)
{
    Common::SetCurrentThreadName("DSP_OpusDecoder_Main");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);

    while (!stop_token.stop_requested())
    {
        uint32_t msg = Receive(MailboxDirection::DSP, stop_token);
        switch (msg)
        {
        case Shutdown:
            Send(MailboxDirection::Host, Message::ShutdownOK);
            return;

        case GetWorkBufferSize:
        {
            int32_t channel_count = static_cast<int32_t>(shared_memory->host_send_data[0]);

            ASSERT(IsValidChannelCount(channel_count));

            shared_memory->dsp_return_data[0] = OpusDecodeObject::GetWorkBufferSize(channel_count);
            Send(MailboxDirection::Host, Message::GetWorkBufferSizeOK);
        }
        break;

        case InitializeDecodeObject:
        {
            uint64_t buffer = shared_memory->host_send_data[0];
            uint64_t buffer_size = shared_memory->host_send_data[1];
            int32_t sample_rate = static_cast<int32_t>(shared_memory->host_send_data[2]);
            int32_t channel_count = static_cast<int32_t>(shared_memory->host_send_data[3]);

            ASSERT(sample_rate >= 0);
            ASSERT(IsValidChannelCount(channel_count));
            ASSERT(buffer_size >= OpusDecodeObject::GetWorkBufferSize(channel_count));

            OpusDecodeObject & decoder_object = OpusDecodeObject::Initialize(buffer, buffer);
            shared_memory->dsp_return_data[0] = decoder_object.InitializeDecoder(sample_rate, channel_count);

            Send(MailboxDirection::Host, Message::InitializeDecodeObjectOK);
        }
        break;

        case ShutdownDecodeObject:
        {
            uint64_t buffer = shared_memory->host_send_data[0];
            [[maybe_unused]] uint64_t buffer_size = shared_memory->host_send_data[1];

            OpusDecodeObject & decoder_object = OpusDecodeObject::Initialize(buffer, buffer);
            shared_memory->dsp_return_data[0] = decoder_object.Shutdown();

            Send(MailboxDirection::Host, Message::ShutdownDecodeObjectOK);
        }
        break;

        case DecodeInterleaved:
        {
            const uint64_t start_time = host.GlobalTimeUs();

            uint64_t buffer = shared_memory->host_send_data[0];
            uint64_t input_data = shared_memory->host_send_data[1];
            uint64_t input_data_size = shared_memory->host_send_data[2];
            uint64_t output_data = shared_memory->host_send_data[3];
            uint64_t output_data_size = shared_memory->host_send_data[4];
            uint32_t final_range = static_cast<uint32_t>(shared_memory->host_send_data[5]);
            uint64_t reset_requested = shared_memory->host_send_data[6];

            uint32_t decoded_samples{0};

            OpusDecodeObject & decoder_object = OpusDecodeObject::Initialize(buffer, buffer);
            int32_t error_code{OPUS_OK};
            if (reset_requested)
            {
                error_code = decoder_object.ResetDecoder();
            }

            if (error_code == OPUS_OK)
            {
                error_code = decoder_object.Decode(decoded_samples, output_data, output_data_size, input_data, input_data_size);
            }

            if (error_code == OPUS_OK)
            {
                if (final_range && decoder_object.GetFinalRange() != final_range)
                {
                    error_code = OPUS_INVALID_PACKET;
                }
            }

            const uint64_t end_time = host.GlobalTimeUs();
            shared_memory->dsp_return_data[0] = error_code;
            shared_memory->dsp_return_data[1] = decoded_samples;
            shared_memory->dsp_return_data[2] = end_time - start_time;

            Send(MailboxDirection::Host, Message::DecodeInterleavedOK);
        }
        break;

        case MapMemory:
        {
            [[maybe_unused]] uint64_t buffer = shared_memory->host_send_data[0];
            [[maybe_unused]] uint64_t buffer_size = shared_memory->host_send_data[1];
            Send(MailboxDirection::Host, Message::MapMemoryOK);
        }
        break;

        case UnmapMemory:
        {
            [[maybe_unused]] uint64_t buffer = shared_memory->host_send_data[0];
            [[maybe_unused]] uint64_t buffer_size = shared_memory->host_send_data[1];
            Send(MailboxDirection::Host, Message::UnmapMemoryOK);
        }
        break;

        case GetWorkBufferSizeForMultiStream:
        {
            int32_t total_stream_count = static_cast<int32_t>(shared_memory->host_send_data[0]);
            int32_t stereo_stream_count = static_cast<int32_t>(shared_memory->host_send_data[1]);

            ASSERT(IsValidMultiStreamStreamCounts(total_stream_count, stereo_stream_count));

            shared_memory->dsp_return_data[0] = OpusMultiStreamDecodeObject::GetWorkBufferSize(total_stream_count, stereo_stream_count);
            Send(MailboxDirection::Host, Message::GetWorkBufferSizeForMultiStreamOK);
        }
        break;

        case InitializeMultiStreamDecodeObject:
        {
            uint64_t buffer = shared_memory->host_send_data[0];
            uint64_t buffer_size = shared_memory->host_send_data[1];
            int32_t sample_rate = static_cast<int32_t>(shared_memory->host_send_data[2]);
            int32_t channel_count = static_cast<int32_t>(shared_memory->host_send_data[3]);
            int32_t total_stream_count = static_cast<int32_t>(shared_memory->host_send_data[4]);
            int32_t stereo_stream_count = static_cast<int32_t>(shared_memory->host_send_data[5]);
            // Nintendo reads the mappings from &host_send_data[6], which is never set and has no
            // room for 255 channels. The host copies the game's mappings into channel_mapping.
            uint8_t * mappings = shared_memory->channel_mapping.data();

            ASSERT(IsValidMultiStreamStreamCounts(total_stream_count, stereo_stream_count));
            ASSERT(sample_rate >= 0);
            ASSERT(buffer_size >= OpusMultiStreamDecodeObject::GetWorkBufferSize(total_stream_count, stereo_stream_count));

            OpusMultiStreamDecodeObject & decoder_object = OpusMultiStreamDecodeObject::Initialize(buffer, buffer);
            shared_memory->dsp_return_data[0] = decoder_object.InitializeDecoder(sample_rate, total_stream_count, channel_count, stereo_stream_count, mappings);

            Send(MailboxDirection::Host, Message::InitializeMultiStreamDecodeObjectOK);
        }
        break;

        case ShutdownMultiStreamDecodeObject:
        {
            uint64_t buffer = shared_memory->host_send_data[0];
            [[maybe_unused]] uint64_t buffer_size = shared_memory->host_send_data[1];

            OpusMultiStreamDecodeObject & decoder_object = OpusMultiStreamDecodeObject::Initialize(buffer, buffer);
            shared_memory->dsp_return_data[0] = decoder_object.Shutdown();

            Send(MailboxDirection::Host, Message::ShutdownMultiStreamDecodeObjectOK);
        }
        break;

        case DecodeInterleavedForMultiStream:
        {
            const uint64_t start_time = host.GlobalTimeUs();

            uint64_t buffer = shared_memory->host_send_data[0];
            uint64_t input_data = shared_memory->host_send_data[1];
            uint64_t input_data_size = shared_memory->host_send_data[2];
            uint64_t output_data = shared_memory->host_send_data[3];
            uint64_t output_data_size = shared_memory->host_send_data[4];
            uint32_t final_range = static_cast<uint32_t>(shared_memory->host_send_data[5]);
            uint64_t reset_requested = shared_memory->host_send_data[6];

            uint32_t decoded_samples{0};

            OpusMultiStreamDecodeObject & decoder_object = OpusMultiStreamDecodeObject::Initialize(buffer, buffer);
            int32_t error_code{OPUS_OK};
            if (reset_requested)
            {
                error_code = decoder_object.ResetDecoder();
            }

            if (error_code == OPUS_OK)
            {
                error_code = decoder_object.Decode(decoded_samples, output_data, output_data_size, input_data, input_data_size);
            }

            if (error_code == OPUS_OK)
            {
                if (final_range && decoder_object.GetFinalRange() != final_range)
                {
                    error_code = OPUS_INVALID_PACKET;
                }
            }

            const uint64_t end_time = host.GlobalTimeUs();
            shared_memory->dsp_return_data[0] = error_code;
            shared_memory->dsp_return_data[1] = decoded_samples;
            shared_memory->dsp_return_data[2] = end_time - start_time;

            Send(MailboxDirection::Host, Message::DecodeInterleavedForMultiStreamOK);
        }
        break;

        default:
            LOG_ERROR(Service_Audio, "Invalid OpusDecoder command {}", msg);
            continue;
        }
    }
}
