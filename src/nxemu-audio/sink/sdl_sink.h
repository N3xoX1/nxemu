// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "nxemu-audio/sink/sink.h"

class AudioSinkStream;

class SDLSink final : public AudioSink
{
public:
    explicit SDLSink(std::string_view device_id);
    ~SDLSink() override;

    AudioSinkStream * AcquireSinkStream(IAudioHost & host, uint32_t system_channels, const std::string & name, AudioStreamType type) override;

    void CloseStream(AudioSinkStream * stream) override;

    void CloseStreams() override;

    float GetDeviceVolume() const override;

    void SetDeviceVolume(float volume) override;

    void SetSystemVolume(float volume) override;

    PlayingChannels GetPlayingChannels() const override;

protected:
    bool OutputDeviceChanged() override;
    uint32_t QueryHostChannels() override;
    std::string OutputDeviceName() const override;
    uint32_t ReopenPlayback(uint32_t channels) override;

private:
    void CloseStreamDevices();

    // Reads the output's own layout. Only right while no playback stream has it open, or
    // once SDL reported a new format for it.
    uint32_t ProbeOutputChannels() const;

    std::string output_device;
    std::string input_device;
    // The system default output at the last check, when streams follow it
    std::string default_output;
    // Channels the output played when it was last probed
    uint32_t output_channels{2};
    // Set when SDL reports a new format for a playback device
    std::atomic<bool> format_changed{};
    // Guards sink_streams, which the output monitor walks
    mutable std::mutex streams_mutex;
    std::vector<AudioSinkStreamPtr> sink_streams;
};

std::vector<std::string> ListSDLSinkDevices(bool capture);

bool IsSDLSuitable();
