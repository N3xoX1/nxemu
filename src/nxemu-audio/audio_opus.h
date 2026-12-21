#pragma once

#include <mutex>
#include <nxemu-module-spec/audio.h>
#include <yuzu_audio_core/adsp/apps/opus/opus_decoder.h>
#include <yuzu_audio_core/adsp/apps/opus/shared_memory.h>

class AudioOpus : public IAudioOpus
{
public:
    explicit AudioOpus(AudioCore::ADSP::OpusDecoder::OpusDecoder & decoder);

    AudioOpus(const AudioOpus &) = delete;
    AudioOpus & operator=(const AudioOpus &) = delete;

    bool IsRunning() const override;
    uint32_t WorkBufferSize(uint32_t channels) override;
    uint32_t WorkBufferSizeForMultiStream(uint32_t totalStreams, uint32_t stereoStreams) override;
    AudioOpusResult InitializeDecodeObject(uint32_t sampleRate, uint32_t channels, void * buffer, uint64_t bufferSize) override;
    AudioOpusResult InitializeMultiStreamDecodeObject(uint32_t sampleRate, uint32_t channels, uint32_t totalStreams, uint32_t stereoStreams, const uint8_t * mappings, void * buffer, uint64_t bufferSize) override;
    AudioOpusResult ShutdownDecodeObject(void * buffer, uint64_t bufferSize) override;
    AudioOpusResult ShutdownMultiStreamDecodeObject(void * buffer, uint64_t bufferSize) override;
    AudioOpusResult DecodeInterleaved(void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset) override;
    AudioOpusResult DecodeInterleavedForMultiStream(void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset) override;
    bool MapMemory(void * buffer, uint64_t bufferSize) override;
    bool UnmapMemory(void * buffer, uint64_t bufferSize) override;

private:
    // False when the decoder answers with anything but expected
    bool Exchange(uint32_t message, uint32_t expected);
    AudioOpusResult Decode(uint32_t message, uint32_t expected, void * output, uint64_t outputSize, const void * input, uint64_t inputSize, void * buffer, bool reset);

    AudioCore::ADSP::OpusDecoder::OpusDecoder & m_decoder;
    std::mutex m_mutex;
    AudioCore::ADSP::OpusDecoder::SharedMemory m_sharedMemory;
};
