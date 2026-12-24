// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nxemu-audio/sink/sink_stream.h"
#include "nxemu-audio/sink/speaker_layout.h"

namespace Common
{
class Event;
}

constexpr char auto_device_name[] = "auto";

class AudioSink
{
public:
    virtual ~AudioSink() = default;
    virtual void CloseStream(AudioSinkStream * stream) = 0;

    virtual void CloseStreams() = 0;

    // Do not free the returned stream: close it with CloseStream. system_channels may differ
    // from the device's channel count.
    virtual AudioSinkStream * AcquireSinkStream(IAudioHost & host, uint32_t system_channels, const std::string & name, AudioStreamType type) = 0;

    // The channels the playback streams carry now, 2 or 6: a 5.1 game on a stereo output is
    // mixed down to it.
    uint32_t GetDeviceChannels() const
    {
        return device_channels.load(std::memory_order_relaxed);
    }

    // 6 while surround is allowed, whatever the output, so that a 5.1 game keeps its 5.1 mix when
    // the output changes.
    uint32_t GetGuestChannels() const
    {
        return guest_channels.load(std::memory_order_relaxed);
    }

    // The channels the host output played at the last check: 6 with 5.1 speakers, otherwise 2.
    uint32_t GetHostChannels() const
    {
        return host_channels.load(std::memory_order_relaxed);
    }

    // Reopens the playback streams when the layout changes, and returns whether the layout games
    // are told about changed. Never called from an audio callback.
    bool UpdateOutput(bool allow_surround)
    {
        const bool device_changed = OutputDeviceChanged();
        const uint32_t host = speaker_layout.HostChannels(QueryHostChannels(), OutputDeviceName());
        if (device_changed || host != GetHostChannels())
        {
            // Another output, or the same one set up again: a refused layout gets a new try.
            refused_channels = 0;
        }
        host_channels.store(host, std::memory_order_relaxed);
        uint32_t wanted = allow_surround ? host : 2U;
        if (wanted == refused_channels)
        {
            wanted = 2U;
        }
        if (wanted != GetDeviceChannels() || device_changed || RetryClosedPlayback())
        {
            if (ReopenPlayback(wanted) < wanted)
            {
                refused_channels = wanted;
            }
            if (!playback_closed)
            {
                retry_interval = 1;
                closed_checks = 0;
            }
        }
        const uint32_t guest = allow_surround ? 6U : 2U;
        return guest_channels.exchange(guest, std::memory_order_relaxed) != guest;
    }

    // What the playing playback streams receive and play, all 0 if none plays.
    struct PlayingChannels
    {
        // The most channels a stream receives from the game
        uint32_t source;
        // The fewest channels a stream plays with
        uint32_t output;
    };

    virtual PlayingChannels GetPlayingChannels() const
    {
        return {};
    }

    virtual float GetDeviceVolume() const = 0;

    virtual void SetDeviceVolume(float volume) = 0;

    virtual void SetSystemVolume(float volume) = 0;

protected:
    // Whether the output became another device since the last call. A backend that cannot read a
    // device's own layout while it is open closes it here.
    virtual bool OutputDeviceChanged()
    {
        return false;
    }

    // May block briefly.
    virtual uint32_t QueryHostChannels()
    {
        return 2;
    }

    // Empty when the streams follow the system's default output.
    virtual std::string OutputDeviceName() const
    {
        return {};
    }

    // Stores the layout the streams got in device_channels under the same lock as stream creation,
    // and returns fewer channels when the device refused the layout.
    virtual uint32_t ReopenPlayback(uint32_t channels)
    {
        device_channels.store(channels, std::memory_order_relaxed);
        return channels;
    }

    // Opens every stream in one layout and returns the fewest channels one got.
    uint32_t OpenStreams(const std::vector<AudioSinkStreamPtr> & streams, uint32_t layout)
    {
        uint32_t opened = layout;
        playback_closed = false;
        for (const AudioSinkStreamPtr & stream : streams)
        {
            const uint32_t got = stream->SetDeviceChannels(layout);
            if (got == 0)
            {
                // No hardware stream: the output is tried again at a later check.
                playback_closed = true;
            }
            else
            {
                opened = std::min(opened, got);
            }
        }
        return opened;
    }

    // Reopens the playback streams of a backend, all in one layout. Needs its streams lock.
    uint32_t ReopenStreams(const std::vector<AudioSinkStreamPtr> & streams, uint32_t channels)
    {
        uint32_t opened = OpenStreams(streams, channels);
        if (opened < channels)
        {
            // One stream fell back to stereo: the others follow, so that all play the same.
            opened = OpenStreams(streams, opened);
        }
        device_channels.store(opened, std::memory_order_relaxed);
        return opened;
    }

    // Whether a closed playback stream is due another try: after one check, then two, up to eight
    // while the output stays unavailable; a new output is tried at once. Monitor only.
    bool RetryClosedPlayback()
    {
        if (!playback_closed || ++closed_checks < retry_interval)
        {
            return false;
        }
        closed_checks = 0;
        retry_interval = std::min(retry_interval * 2, 8U);
        return true;
    }

    // What the playing playback streams of a backend receive and play. Needs its streams lock.
    static PlayingChannels PlayingChannelsOf(const std::vector<AudioSinkStreamPtr> & streams)
    {
        PlayingChannels playing{};
        for (const AudioSinkStreamPtr & stream : streams)
        {
            if (stream && stream->GetType() != AudioStreamType::In && !stream->IsPaused())
            {
                playing.source = std::max(playing.source, stream->GetSystemChannels());
                const uint32_t output = stream->GetDeviceChannels();
                playing.output = playing.output == 0 ? output : std::min(playing.output, output);
            }
        }
        return playing;
    }

    // Channels of the playback streams, read by the renderer and games
    std::atomic<uint32_t> device_channels{2};
    // Channels the host output played at the last check
    std::atomic<uint32_t> host_channels{2};
    // Channels games are told is active
    std::atomic<uint32_t> guest_channels{2};
    // A layout the device refused, not tried again until the output changes. Monitor only.
    uint32_t refused_channels{};
    // Reads the speakers of the host output for the surround policy. Monitor only.
    SpeakerLayout speaker_layout;
    // A playback stream has no hardware stream since the last reopen. Monitor only.
    bool playback_closed{};
    // Checks since the last try to reopen it, and checks until the next one. Monitor only.
    uint32_t closed_checks{};
    uint32_t retry_interval{1};
    // Device volume set by the guest, kept for streams opened later. Needs the streams lock
    // in backends that have one.
    float device_volume{1.0f};
};
