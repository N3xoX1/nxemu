// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <string>
#include <vector>

#include <cubeb/cubeb.h>

#include "nxemu-audio/sink/sink.h"

namespace AudioCore::Sink {
class SinkStream;

class CubebSink final : public Sink {
public:
    explicit CubebSink(std::string_view device_id);
    ~CubebSink() override;

    SinkStream* AcquireSinkStream(IAudioHost& host, u32 system_channels,
                                  const std::string& name, StreamType type) override;

    void CloseStream(SinkStream* stream) override;

    void CloseStreams() override;

    f32 GetDeviceVolume() const override;

    void SetDeviceVolume(f32 volume) override;

    void SetSystemVolume(f32 volume) override;

    PlayingChannels GetPlayingChannels() const override;

protected:
    u32 QueryHostChannels() override;
    std::string OutputDeviceName() const override;
    u32 ReopenPlayback(u32 channels) override;

private:
    cubeb* ctx{};
    cubeb_devid output_device{};
    cubeb_devid input_device{};
    // Name of the chosen output device, empty when streams follow the system default
    std::string chosen_device;
    // Channels of the chosen output device at the last check
    u32 chosen_device_channels{2};
    // Guards sink_streams, which the output monitor walks
    mutable std::mutex streams_mutex;
    std::vector<SinkStreamPtr> sink_streams{};

#ifdef _WIN32
    // Cubeb required COM to be initialized multi-threaded on Windows
    u32 com_init_result = 0;
#endif
};

std::vector<std::string> ListCubebSinkDevices(bool capture);

bool IsCubebSuitable();

} // namespace AudioCore::Sink
