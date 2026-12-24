// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/thread.h"
#include "nxemu-audio/common/common.h"
#include "nxemu-audio/sink/sink.h"
#include "nxemu-audio/sink/sink_stream.h"

class NullSinkStreamImpl final : public AudioSinkStream
{
public:
    explicit NullSinkStreamImpl(IAudioHost & host_, AudioStreamType type_) :
        AudioSinkStream{host_, type_}
    {
        consumer = std::jthread([this](std::stop_token stop_token) { Consume(stop_token); });
    }
    ~NullSinkStreamImpl() override
    {
    }

    void AppendBuffer(AudioSinkBuffer & buffer, std::span<int16_t>) override
    {
        // Queue only the buffer, for its timing: AppendBuffer would scale the samples in place, in
        // the game's own memory for audio out.
        AudioSinkStream::AppendBuffer(buffer, {});
    }
    void Start(bool) override
    {
        paused = false;
    }
    void Stop() override
    {
        SignalPause();
        // Wait for a block in progress, so that nothing is consumed once this returns.
        std::scoped_lock lock{consume_mutex};
    }
    void ClearQueue() override
    {
        // Also called by the renderer to reset a stream that keeps playing, so it must not
        // run while the consumer is in the middle of a block.
        std::scoped_lock lock{consume_mutex};
        AudioSinkStream::ClearQueue();
    }

private:
    // Plays output into nothing, or captures silence, at the device rate. Without it the renderer
    // would run as fast as the game answers, and captured buffers would never be released.
    void Consume(std::stop_token stop_token)
    {
        Common::SetCurrentThreadName("NullSinkStream");
        constexpr std::chrono::microseconds period{TargetSampleCount * 1'000'000ULL / TargetSampleRate};
        std::vector<int16_t> block(TargetSampleCount * GetDeviceChannels());
        std::chrono::steady_clock::time_point next = std::chrono::steady_clock::now();
        while (!stop_token.stop_requested())
        {
            next += period;
            std::this_thread::sleep_until(next);
            {
                std::scoped_lock lock{consume_mutex};
                if (!paused)
                {
                    if (type == AudioStreamType::In)
                    {
                        ProcessAudioIn(block, TargetSampleCount);
                    }
                    else
                    {
                        ProcessAudioOutAndRender(block, TargetSampleCount);
                    }
                }
            }
            // Catch up after a late wake-up, but not with more than 20 blocks.
            next = std::max(next, std::chrono::steady_clock::now() - 20 * period);
        }
    }

    // Held while a block is consumed, so that Stop and ClearQueue wait for it
    std::mutex consume_mutex;
    std::jthread consumer;
};

// For when no audio out is wanted: output plays in real time into nothing, capture is silent.
class NullSink final : public AudioSink
{
public:
    explicit NullSink(std::string_view)
    {
    }
    ~NullSink() override = default;

    AudioSinkStream * AcquireSinkStream(IAudioHost & host, uint32_t system_channels_, const std::string &, AudioStreamType type) override
    {
        AudioSinkStreamPtr & stream = sink_streams.emplace_back(std::make_unique<NullSinkStreamImpl>(host, type));
        stream->SetSystemChannels(system_channels_);
        stream->SetDeviceVolume(device_volume);
        return stream.get();
    }

    void CloseStream(AudioSinkStream * stream) override
    {
        std::erase_if(sink_streams, [stream](const AudioSinkStreamPtr & s) { return s.get() == stream; });
    }
    void CloseStreams() override
    {
        sink_streams.clear();
    }
    float GetDeviceVolume() const override
    {
        return device_volume;
    }
    void SetDeviceVolume(float volume) override
    {
        device_volume = volume;
        for (AudioSinkStreamPtr & stream : sink_streams)
        {
            stream->SetDeviceVolume(volume);
        }
    }
    void SetSystemVolume(float volume) override
    {
        for (AudioSinkStreamPtr & stream : sink_streams)
        {
            stream->SetSystemVolume(volume);
        }
    }

private:
    std::vector<AudioSinkStreamPtr> sink_streams{};
};
