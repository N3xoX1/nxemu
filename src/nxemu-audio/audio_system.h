#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <nxemu-module-spec/audio.h>
#include <vector>
#include <yuzu_audio_core/adsp/adsp.h>
#include <yuzu_audio_core/sink/sink.h>
#include <common/polyfill_thread.h>

class AudioOpus;
class AudioStream;

class AudioSystem : public IAudio
{
public:
    AudioSystem();
    ~AudioSystem();

    AudioSystem(const AudioSystem &) = delete;
    AudioSystem & operator=(const AudioSystem &) = delete;

    // IAudio
    bool StartAudio(IAudioHost & host) override;
    void StopAudio() override;
    IAudioRenderer & Renderer() override;
    IAudioOpus & Opus() override;
    IAudioStream * OpenStream(AudioStreamType type, uint32_t channels, const char * name) override;
    void CloseStream(IAudioStream * stream) override;
    uint32_t GuestChannels() const override;
    uint32_t DeviceChannels() const override;
    float DeviceVolume() const override;
    void SetDeviceVolume(float volume) override;
    uint32_t SelectedSinkId() const override;
    void GetSinkIds(uint32_t * ids, uint32_t maxCount, uint32_t * actualCount) override;
    void GetDeviceListForSink(uint32_t sinkId, bool capture, DeviceEnumCallback callback, void * userData) override;
    AudioOutputStatus OutputStatus() const override;

private:
    void MonitorOutput(std::stop_token stop_token);
    void PublishStatus(bool running, bool surroundAllowed);

    IAudioHost * m_host{nullptr};
    std::unique_ptr<AudioCore::Sink::Sink> m_outputSink;
    std::unique_ptr<AudioCore::Sink::Sink> m_inputSink;
    std::unique_ptr<AudioCore::ADSP::ADSP> m_adsp;
    std::unique_ptr<AudioOpus> m_opus;
    std::mutex m_streamsMutex;
    std::vector<std::unique_ptr<AudioStream>> m_streams;
    // One word, so a reader never mixes two monitor passes: a byte per field
    std::atomic<uint32_t> m_publishedStatus{0};
    std::jthread m_outputMonitor;
};
