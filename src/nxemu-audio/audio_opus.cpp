#include "audio_opus.h"
#include <algorithm>
#include <cstring>
#include <yuzu_audio_core/common/common.h>
#include <yuzu_common/logging/log.h>

using namespace AudioCore::ADSP;
using OpusMessage = AudioCore::ADSP::OpusDecoder::Message;

AudioOpus::AudioOpus(OpusDecoder::OpusDecoder & decoder) :
    m_decoder(decoder)
{
    m_decoder.SetSharedMemory(m_sharedMemory);
}

bool AudioOpus::IsRunning() const
{
    return m_decoder.IsRunning();
}

bool AudioOpus::Exchange(uint32_t message, uint32_t expected)
{
    m_decoder.Send(Direction::DSP, message);
    const uint32_t answer = m_decoder.Receive(Direction::Host);
    if (answer != expected)
    {
        LOG_ERROR(Service_Audio, "OpusDecoder returned invalid message. Expected {} got {}", expected, answer);
        return false;
    }
    return true;
}

uint32_t AudioOpus::WorkBufferSize(uint32_t channels)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = channels;
    if (!Exchange(OpusMessage::GetWorkBufferSize, OpusMessage::GetWorkBufferSizeOK))
    {
        return 0;
    }
    return static_cast<uint32_t>(m_sharedMemory.dsp_return_data[0]);
}

uint32_t AudioOpus::WorkBufferSizeForMultiStream(uint32_t totalStreams, uint32_t stereoStreams)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = totalStreams;
    m_sharedMemory.host_send_data[1] = stereoStreams;
    if (!Exchange(OpusMessage::GetWorkBufferSizeForMultiStream, OpusMessage::GetWorkBufferSizeForMultiStreamOK))
    {
        return 0;
    }
    return static_cast<uint32_t>(m_sharedMemory.dsp_return_data[0]);
}

AudioOpusResult AudioOpus::InitializeDecodeObject(uint32_t sampleRate, uint32_t channels, void * buffer, uint64_t bufferSize)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = bufferSize;
    m_sharedMemory.host_send_data[2] = sampleRate;
    m_sharedMemory.host_send_data[3] = channels;

    AudioOpusResult result{};
    result.dspResponded = Exchange(OpusMessage::InitializeDecodeObject, OpusMessage::InitializeDecodeObjectOK);
    result.error = static_cast<int32_t>(m_sharedMemory.dsp_return_data[0]);
    return result;
}

AudioOpusResult AudioOpus::InitializeMultiStreamDecodeObject(uint32_t sampleRate, uint32_t channels, uint32_t totalStreams, uint32_t stereoStreams, const uint8_t * mappings, void * buffer, uint64_t bufferSize)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = bufferSize;
    m_sharedMemory.host_send_data[2] = sampleRate;
    m_sharedMemory.host_send_data[3] = channels;
    m_sharedMemory.host_send_data[4] = totalStreams;
    m_sharedMemory.host_send_data[5] = stereoStreams;
    std::memcpy(m_sharedMemory.channel_mapping.data(), mappings, std::min<uint64_t>(channels, m_sharedMemory.channel_mapping.size()));

    AudioOpusResult result{};
    result.dspResponded = Exchange(OpusMessage::InitializeMultiStreamDecodeObject, OpusMessage::InitializeMultiStreamDecodeObjectOK);
    result.error = static_cast<int32_t>(m_sharedMemory.dsp_return_data[0]);
    return result;
}

AudioOpusResult AudioOpus::ShutdownDecodeObject(void * buffer, uint64_t bufferSize)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = bufferSize;

    AudioOpusResult result{};
    result.dspResponded = Exchange(OpusMessage::ShutdownDecodeObject, OpusMessage::ShutdownDecodeObjectOK);
    result.error = static_cast<int32_t>(m_sharedMemory.dsp_return_data[0]);
    return result;
}

AudioOpusResult AudioOpus::ShutdownMultiStreamDecodeObject(void * buffer, uint64_t bufferSize)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = bufferSize;

    AudioOpusResult result{};
    result.dspResponded = Exchange(OpusMessage::ShutdownMultiStreamDecodeObject, OpusMessage::ShutdownMultiStreamDecodeObjectOK);
    result.error = static_cast<int32_t>(m_sharedMemory.dsp_return_data[0]);
    return result;
}

AudioOpusResult AudioOpus::Decode(uint32_t message, uint32_t expected, void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = reinterpret_cast<uint64_t>(input);
    m_sharedMemory.host_send_data[2] = inputSize;
    m_sharedMemory.host_send_data[3] = reinterpret_cast<uint64_t>(output);
    m_sharedMemory.host_send_data[4] = outputSize;
    m_sharedMemory.host_send_data[5] = 0;
    m_sharedMemory.host_send_data[6] = reset;

    AudioOpusResult result{};
    result.dspResponded = Exchange(message, expected);
    if (result.dspResponded)
    {
        result.error = static_cast<int32_t>(m_sharedMemory.dsp_return_data[0]);
        result.sampleCount = static_cast<uint32_t>(m_sharedMemory.dsp_return_data[1]);
        result.timeTakenUs = m_sharedMemory.dsp_return_data[2];
    }
    return result;
}

AudioOpusResult AudioOpus::DecodeInterleaved(void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset)
{
    return Decode(OpusMessage::DecodeInterleaved, OpusMessage::DecodeInterleavedOK, output, outputSize, input, inputSize, buffer, reset);
}

AudioOpusResult AudioOpus::DecodeInterleavedForMultiStream(void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset)
{
    return Decode(OpusMessage::DecodeInterleavedForMultiStream, OpusMessage::DecodeInterleavedForMultiStreamOK, output, outputSize, input, inputSize, buffer, reset);
}

bool AudioOpus::MapMemory(void * buffer, uint64_t bufferSize)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = bufferSize;
    return Exchange(OpusMessage::MapMemory, OpusMessage::MapMemoryOK);
}

bool AudioOpus::UnmapMemory(void * buffer, uint64_t bufferSize)
{
    std::scoped_lock lock{m_mutex};
    m_sharedMemory.host_send_data[0] = reinterpret_cast<uint64_t>(buffer);
    m_sharedMemory.host_send_data[1] = bufferSize;
    return Exchange(OpusMessage::UnmapMemory, OpusMessage::UnmapMemoryOK);
}
