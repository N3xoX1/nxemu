// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <nxemu-module-spec/audio.h>

#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "nxemu-audio/common/common.h"
#include "nxemu-audio/sink/reader_writer_queue.h"
#include "nxemu-audio/sink/ring_buffer.h"

struct AudioSinkBuffer
{
    uint64_t frames;
    uint64_t frames_played;
    uint64_t tag;
    bool consumed;
    // Samples per frame as queued; the callback converts to the device layout.
    uint32_t channels;
    // The first frames whose samples are in the ring; the rest found no room and play as
    // silence, so that the buffer still lasts what the game submitted.
    uint64_t stored_frames;
};

// Buffers play in the order they were appended, so IsBufferConsumed must be checked in that
// order: skipping one leaves the queue stuck until ClearQueue.
class AudioSinkStream
{
public:
    explicit AudioSinkStream(IAudioHost & host_, AudioStreamType type_) :
        host{host_},
        type{type_}
    {
    }
    virtual ~AudioSinkStream()
    {
    }

    virtual void Finalize()
    {
    }

    virtual void Start(bool resume = false)
    {
    }

    virtual void Stop()
    {
    }

    // Keeps queued audio and falls back to stereo on a refused layout. Returns 0 when no hardware
    // stream could open. Never called from the audio callback.
    virtual uint32_t SetDeviceChannels(uint32_t channels)
    {
        return channels;
    }

    AudioStreamType GetType() const
    {
        return type;
    }

    bool IsPaused() const
    {
        return paused;
    }

    uint32_t GetSystemChannels() const
    {
        return system_channels.load(std::memory_order_relaxed);
    }

    void SetSystemChannels(uint32_t channels)
    {
        system_channels.store(channels, std::memory_order_relaxed);
    }

    uint32_t GetDeviceChannels() const
    {
        return device_channels.load(std::memory_order_relaxed);
    }

    float GetSystemVolume() const
    {
        return system_volume;
    }

    float GetDeviceVolume() const
    {
        return device_volume;
    }

    void SetSystemVolume(float volume_)
    {
        system_volume = volume_;
    }

    void SetDeviceVolume(float volume_)
    {
        device_volume = volume_;
    }

    uint32_t GetQueueSize() const
    {
        return queued_buffers.load();
    }

    void SetRingSize(uint32_t ring_size)
    {
        max_queue_size = ring_size;
    }

    virtual void AppendBuffer(AudioSinkBuffer & buffer, std::span<int16_t> samples);

    // Audio in only. May return fewer than num_samples.
    virtual std::vector<int16_t> ReleaseBuffer(uint64_t num_samples);

    // A stream whose buffers are consumed by its own thread waits for it here.
    virtual void ClearQueue();

    void ProcessAudioIn(std::span<const int16_t> input_buffer, uint64_t num_frames);

    void ProcessAudioOutAndRender(std::span<int16_t> output_buffer, uint64_t num_frames);

    uint64_t GetExpectedPlayedSampleCount();

    void WaitFreeSpace(std::stop_token stop_token);

protected:
    // Unblocks the ADSP waiting on a paused stream.
    void SignalPause();

    // The hardware stream must be stopped.
    void ResetDeviceChannels(uint32_t channels);

protected:
    IAudioHost & host;
    AudioStreamType type;
    std::atomic<uint32_t> system_channels{2};
    // Channels of the hardware stream, changed only while it is stopped
    std::atomic<uint32_t> device_channels{2};
    std::atomic<bool> paused{true};
    std::string name{};

private:
    // Samples stay in the game's layout: 43,690 frames of 5.1 (910 ms), no less time than the
    // stereo queued when 5.1 was mixed down on the way in.
    RingBuffer<int16_t, 0x40000> samples_buffer;
    Common::ReaderWriterQueue<AudioSinkBuffer> queue;
    AudioSinkBuffer playing_buffer{};
    // The last played (or received) frame of audio, used when the callback underruns
    std::array<int16_t, MaxChannels> last_frame{};
    // Tracks whether the previous callback underran so resumption ramps smoothly without popping
    bool had_underrun{false};
    // Queued samples read before conversion to the device layout, used only by the callback
    std::array<int16_t, TargetSampleCount * MaxChannels> convert_buffer{};
    std::atomic<uint32_t> queued_buffers{};
    // The ring size for audio out buffers (usually 4, rarely 2 or 8)
    uint32_t max_queue_size{};
    std::mutex sample_count_lock;
    uint64_t min_played_sample_count{};
    uint64_t max_played_sample_count{};
    std::chrono::nanoseconds last_sample_count_update_time{};
    float system_volume{1.0f};
    float device_volume{1.0f}; // Set by IAudioDevice
    // Signalled when ring buffer entries are consumed
    std::condition_variable_any release_cv;
    std::mutex release_mutex;
};

using AudioSinkStreamPtr = std::unique_ptr<AudioSinkStream>;
