// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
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
#include "yuzu_common/common_types.h"

namespace AudioCore::Sink
{

enum class StreamType
{
    Render,
    Out,
    In,
};

struct SinkBuffer
{
    u64 frames;
    u64 frames_played;
    u64 tag;
    bool consumed;
    // Samples per frame as queued; the callback converts to the device layout.
    u32 channels;
    // The first frames whose samples are in the ring; the rest found no room and play as
    // silence, so that the buffer still lasts what the game submitted.
    u64 stored_frames;
};

// Buffers play in the order they were appended, so IsBufferConsumed must be checked in that
// order: skipping one leaves the queue stuck until ClearQueue.
class SinkStream
{
public:
    explicit SinkStream(IAudioHost & host_, StreamType type_) :
        host{host_},
        type{type_}
    {
    }
    virtual ~SinkStream()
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
    virtual u32 SetDeviceChannels(u32 channels)
    {
        return channels;
    }

    StreamType GetType() const
    {
        return type;
    }

    bool IsPaused() const
    {
        return paused;
    }

    u32 GetSystemChannels() const
    {
        return system_channels.load(std::memory_order_relaxed);
    }

    void SetSystemChannels(u32 channels)
    {
        system_channels.store(channels, std::memory_order_relaxed);
    }

    u32 GetDeviceChannels() const
    {
        return device_channels.load(std::memory_order_relaxed);
    }

    f32 GetSystemVolume() const
    {
        return system_volume;
    }

    f32 GetDeviceVolume() const
    {
        return device_volume;
    }

    void SetSystemVolume(f32 volume_)
    {
        system_volume = volume_;
    }

    void SetDeviceVolume(f32 volume_)
    {
        device_volume = volume_;
    }

    u32 GetQueueSize() const
    {
        return queued_buffers.load();
    }

    void SetRingSize(u32 ring_size)
    {
        max_queue_size = ring_size;
    }

    virtual void AppendBuffer(SinkBuffer & buffer, std::span<s16> samples);

    // Audio in only. May return fewer than num_samples.
    virtual std::vector<s16> ReleaseBuffer(u64 num_samples);

    // A stream whose buffers are consumed by its own thread waits for it here.
    virtual void ClearQueue();

    void ProcessAudioIn(std::span<const s16> input_buffer, std::size_t num_frames);

    void ProcessAudioOutAndRender(std::span<s16> output_buffer, std::size_t num_frames);

    u64 GetExpectedPlayedSampleCount();

    void WaitFreeSpace(std::stop_token stop_token);

protected:
    // Unblocks the ADSP waiting on a paused stream.
    void SignalPause();

    // The hardware stream must be stopped.
    void ResetDeviceChannels(u32 channels);

protected:
    IAudioHost & host;
    StreamType type;
    std::atomic<u32> system_channels{2};
    // Channels of the hardware stream, changed only while it is stopped
    std::atomic<u32> device_channels{2};
    std::atomic<bool> paused{true};
    std::string name{};

private:
    // Samples stay in the game's layout: 43,690 frames of 5.1 (910 ms), no less time than the
    // stereo queued when 5.1 was mixed down on the way in.
    Common::RingBuffer<s16, 0x40000> samples_buffer;
    Common::ReaderWriterQueue<SinkBuffer> queue;
    SinkBuffer playing_buffer{};
    // The last played (or received) frame of audio, used when the callback underruns
    std::array<s16, MaxChannels> last_frame{};
    // Tracks whether the previous callback underran so resumption ramps smoothly without popping
    bool had_underrun{false};
    // Queued samples read before conversion to the device layout, used only by the callback
    std::array<s16, TargetSampleCount * MaxChannels> convert_buffer{};
    std::atomic<u32> queued_buffers{};
    // The ring size for audio out buffers (usually 4, rarely 2 or 8)
    u32 max_queue_size{};
    std::mutex sample_count_lock;
    u64 min_played_sample_count{};
    u64 max_played_sample_count{};
    std::chrono::nanoseconds last_sample_count_update_time{};
    f32 system_volume{1.0f};
    f32 device_volume{1.0f}; // Set by IAudioDevice
    // Signalled when ring buffer entries are consumed
    std::condition_variable_any release_cv;
    std::mutex release_mutex;
};

using SinkStreamPtr = std::unique_ptr<SinkStream>;

} // namespace AudioCore::Sink
