// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <string>
#include <vector>

#include <cubeb/cubeb.h>

#include "nxemu-audio/sink/sink.h"

class AudioSinkStream;

class CubebSink final : public AudioSink
{
public:
    explicit CubebSink(std::string_view device_id);
    ~CubebSink() override;

    AudioSinkStream * AcquireSinkStream(IAudioHost & host, uint32_t system_channels, const std::string & name, AudioStreamType type) override;

    void CloseStream(AudioSinkStream * stream) override;

    void CloseStreams() override;

    float GetDeviceVolume() const override;

    void SetDeviceVolume(float volume) override;

    void SetSystemVolume(float volume) override;

    PlayingChannels GetPlayingChannels() const override;

protected:
    uint32_t QueryHostChannels() override;
    std::string OutputDeviceName() const override;
    uint32_t ReopenPlayback(uint32_t channels) override;

private:
    cubeb * ctx{};
    cubeb_devid output_device{};
    cubeb_devid input_device{};
    // Name of the chosen output device, empty when streams follow the system default
    std::string chosen_device;
    // Channels of the chosen output device at the last check
    uint32_t chosen_device_channels{2};
    // Guards sink_streams, which the output monitor walks
    mutable std::mutex streams_mutex;
    std::vector<AudioSinkStreamPtr> sink_streams{};

#ifdef _WIN32
    // Cubeb required COM to be initialized multi-threaded on Windows
    uint32_t com_init_result = 0;
#endif
};

std::vector<std::string> ListCubebSinkDevices(bool capture);

bool IsCubebSuitable();
