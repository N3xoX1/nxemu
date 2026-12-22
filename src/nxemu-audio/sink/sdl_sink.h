// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "nxemu-audio/sink/sink.h"

namespace AudioCore::Sink {
class SinkStream;

class SDLSink final : public Sink {
public:
    explicit SDLSink(std::string_view device_id);
    ~SDLSink() override;

    SinkStream* AcquireSinkStream(IAudioHost& host, u32 system_channels,
                                  const std::string& name, StreamType type) override;

    void CloseStream(SinkStream* stream) override;

    void CloseStreams() override;

    f32 GetDeviceVolume() const override;

    void SetDeviceVolume(f32 volume) override;

    void SetSystemVolume(f32 volume) override;

    PlayingChannels GetPlayingChannels() const override;

protected:
    bool OutputDeviceChanged() override;
    u32 QueryHostChannels() override;
    std::string OutputDeviceName() const override;
    u32 ReopenPlayback(u32 channels) override;

private:
    void CloseStreamDevices();

    // Reads the output's own layout. Only right while no playback stream has it open, or
    // once SDL reported a new format for it.
    u32 ProbeOutputChannels() const;

    std::string output_device;
    std::string input_device;
    // The system default output at the last check, when streams follow it
    std::string default_output;
    // Channels the output played when it was last probed
    u32 output_channels{2};
    // Set when SDL reports a new format for a playback device
    std::atomic<bool> format_changed{};
    // Guards sink_streams, which the output monitor walks
    mutable std::mutex streams_mutex;
    std::vector<SinkStreamPtr> sink_streams;
};

std::vector<std::string> ListSDLSinkDevices(bool capture);

bool IsSDLSuitable();

} // namespace AudioCore::Sink
