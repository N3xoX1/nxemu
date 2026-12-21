#include "audio_system.h"
#include "audio_opus.h"
#include "audio_settings.h"
#include <algorithm>
#include <yuzu_audio_core/sink/sink_details.h>
#include <yuzu_common/logging/log.h>
#include <common/thread.h>

#ifdef _WIN32
#include <objbase.h>
#endif

namespace
{
AudioCore::Sink::StreamType SinkStreamType(AudioStreamType type)
{
    switch (type)
    {
    case AudioStreamType::Render: return AudioCore::Sink::StreamType::Render;
    case AudioStreamType::In: return AudioCore::Sink::StreamType::In;
    case AudioStreamType::Out: return AudioCore::Sink::StreamType::Out;
    }
    return AudioCore::Sink::StreamType::Out;
}
} // namespace

class AudioStream : public IAudioStream
{
public:
    AudioStream(AudioCore::Sink::Sink & sink, AudioCore::Sink::SinkStream * stream) :
        m_sink(sink),
        m_stream(stream)
    {
    }

    ~AudioStream()
    {
        m_sink.CloseStream(m_stream);
    }

    AudioStream(const AudioStream &) = delete;
    AudioStream & operator=(const AudioStream &) = delete;

    void Start() override
    {
        m_stream->Start();
    }

    void Stop() override
    {
        m_stream->Stop();
    }

    void ClearQueue() override
    {
        m_stream->ClearQueue();
    }

    void AppendBuffer(uint64_t tag, uint64_t frames, int16_t * samples, uint64_t sampleCount) override
    {
        AudioCore::Sink::SinkBuffer buffer{
            .frames = frames,
            .frames_played = 0,
            .tag = tag,
            .consumed = false,
        };
        m_stream->AppendBuffer(buffer, {samples, sampleCount});
    }

    void ReleaseBuffer(int16_t * samples, uint64_t sampleCount) override
    {
        const std::vector<int16_t> released = m_stream->ReleaseBuffer(sampleCount);
        const uint64_t copied = std::min<uint64_t>(released.size(), sampleCount);
        std::copy_n(released.begin(), copied, samples);
        std::fill_n(samples + copied, sampleCount - copied, int16_t{0});
    }

    void SetSystemVolume(float volume) override
    {
        m_stream->SetSystemVolume(volume);
    }

    uint64_t ExpectedPlayedSampleCount() override
    {
        return m_stream->GetExpectedPlayedSampleCount();
    }

    void SetRingSize(uint32_t ringSize) override
    {
        m_stream->SetRingSize(ringSize);
    }

private:
    AudioCore::Sink::Sink & m_sink;
    AudioCore::Sink::SinkStream * m_stream;
};

AudioSystem::AudioSystem() = default;

AudioSystem::~AudioSystem()
{
    StopAudio();
}

bool AudioSystem::StartAudio(IAudioHost & host)
{
    if (m_host != nullptr)
    {
        return false;
    }
    m_host = &host;
    m_outputSink = AudioCore::Sink::CreateSinkFromID(audioSettings.sink_id, audioSettings.output_device_id);
    m_inputSink = AudioCore::Sink::CreateSinkFromID(audioSettings.sink_id, audioSettings.input_device_id);
    // Before the renderer opens its streams, so that they start in the right layout
    m_outputSink->UpdateOutput(host.SurroundAllowed());
    LOG_INFO(Audio, "Games get {} channels, output plays {} (host {})", m_outputSink->GetGuestChannels(), m_outputSink->GetDeviceChannels(), m_outputSink->GetHostChannels());
    m_adsp = std::make_unique<AudioCore::ADSP::ADSP>(host, *m_outputSink);
    m_opus = std::make_unique<AudioOpus>(m_adsp->OpusDecoder());
    m_outputMonitor = std::jthread([this](std::stop_token stop_token) { MonitorOutput(stop_token); });
    return true;
}

void AudioSystem::StopAudio()
{
    if (m_host == nullptr)
    {
        return;
    }
    m_outputMonitor = {};
    PublishStatus(false, false);
    {
        std::scoped_lock lock{m_streamsMutex};
        m_streams.clear();
    }
    m_opus.reset();
    m_adsp.reset();
    m_inputSink.reset();
    m_outputSink.reset();
    m_host = nullptr;
}

IAudioRenderer & AudioSystem::Renderer()
{
    return m_adsp->AudioRenderer();
}

IAudioOpus & AudioSystem::Opus()
{
    return *m_opus;
}

IAudioStream * AudioSystem::OpenStream(AudioStreamType type, uint32_t channels, const char * name)
{
    AudioCore::Sink::Sink & sink = type == AudioStreamType::In ? *m_inputSink : *m_outputSink;
    AudioCore::Sink::SinkStream * sinkStream = sink.AcquireSinkStream(*m_host, channels, name, SinkStreamType(type));
    if (sinkStream == nullptr)
    {
        return nullptr;
    }
    std::scoped_lock lock{m_streamsMutex};
    return m_streams.emplace_back(std::make_unique<AudioStream>(sink, sinkStream)).get();
}

void AudioSystem::CloseStream(IAudioStream * stream)
{
    std::scoped_lock lock{m_streamsMutex};
    std::erase_if(m_streams, [stream](const std::unique_ptr<AudioStream> & entry) { return entry.get() == stream; });
}

uint32_t AudioSystem::GuestChannels() const
{
    return m_outputSink->GetGuestChannels();
}

uint32_t AudioSystem::DeviceChannels() const
{
    return m_outputSink->GetDeviceChannels();
}

float AudioSystem::DeviceVolume() const
{
    return m_outputSink->GetDeviceVolume();
}

void AudioSystem::SetDeviceVolume(float volume)
{
    m_outputSink->SetDeviceVolume(volume);
}

uint32_t AudioSystem::SelectedSinkId() const
{
    return static_cast<uint32_t>(audioSettings.sink_id);
}

void AudioSystem::GetSinkIds(uint32_t * ids, uint32_t maxCount, uint32_t * actualCount)
{
    const std::vector<AudioCore::Sink::AudioEngine> sinkIds = AudioCore::Sink::GetSinkIDs();
    const uint32_t count = static_cast<uint32_t>(sinkIds.size());
    if (actualCount != nullptr)
    {
        *actualCount = count;
    }
    for (uint32_t i = 0, n = std::min(count, maxCount); ids != nullptr && i < n; i++)
    {
        ids[i] = static_cast<uint32_t>(sinkIds[i]);
    }
}

void AudioSystem::GetDeviceListForSink(uint32_t sinkId, bool capture, DeviceEnumCallback callback, void * userData)
{
    const std::vector<std::string> devices = AudioCore::Sink::GetDeviceListForSink(static_cast<AudioCore::Sink::AudioEngine>(sinkId), capture);
    for (const std::string & device : devices)
    {
        callback(device.c_str(), userData);
    }
}

AudioOutputStatus AudioSystem::OutputStatus() const
{
    const uint32_t packed = m_publishedStatus.load(std::memory_order_relaxed);
    return {packed & 0xFF, packed >> 8 & 0xFF, packed >> 16 & 0xFF, (packed >> 24 & 1) != 0};
}

void AudioSystem::PublishStatus(bool running, bool surroundAllowed)
{
    uint32_t packed = 0;
    if (running)
    {
        // What the streams play, which is less than asked when a device refused 5.1
        const AudioCore::Sink::Sink::PlayingChannels playing = m_outputSink->GetPlayingChannels();
        packed = (playing.output & 0xFF) | (m_outputSink->GetHostChannels() & 0xFF) << 8 | (playing.source & 0xFF) << 16 | (surroundAllowed ? 1U : 0U) << 24;
    }
    m_publishedStatus.store(packed, std::memory_order_relaxed);
}

void AudioSystem::MonitorOutput(std::stop_token stop_token)
{
    Common::SetCurrentThreadName("AudioOutputMonitor");
#ifdef _WIN32
    // Cubeb reads the default output through COM
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
    // The sound mode is checked more often than the device so a click on the badge is heard at once
    constexpr int ChecksPerQuery = 10;
    bool allowed = m_host->SurroundAllowed();
    int checks = 0;
    while (Common::StoppableTimedWait(stop_token, std::chrono::milliseconds{100}))
    {
        const bool nowAllowed = m_host->SurroundAllowed();
        if (++checks < ChecksPerQuery && nowAllowed == allowed)
        {
            continue;
        }
        checks = 0;
        allowed = nowAllowed;
        const uint32_t playing = m_outputSink->GetDeviceChannels();
        const bool gamesTold = m_outputSink->UpdateOutput(allowed);
        if (gamesTold || playing != m_outputSink->GetDeviceChannels())
        {
            LOG_INFO(Audio, "Games get {} channels, output now plays {} (host {})", m_outputSink->GetGuestChannels(), m_outputSink->GetDeviceChannels(), m_outputSink->GetHostChannels());
        }
        if (gamesTold)
        {
            m_host->GuestChannelsChanged();
        }
        PublishStatus(true, allowed);
    }
#ifdef _WIN32
    if (SUCCEEDED(com))
    {
        CoUninitialize();
    }
#endif
}
