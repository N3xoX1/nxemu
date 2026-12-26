// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <span>

#include "core/audio/audio_core.h"
#include "core/audio/common/feature_support.h"
#include "core/audio/renderer/audio_device.h"
#include "core/core.h"

namespace AudioCore::Renderer {

constexpr std::array usb_device_names{
    AudioDevice::AudioDeviceName{"AudioStereoJackOutput"},
    AudioDevice::AudioDeviceName{"AudioBuiltInSpeakerOutput"},
    AudioDevice::AudioDeviceName{"AudioTvOutput"},
    AudioDevice::AudioDeviceName{"AudioUsbDeviceOutput"},
};

constexpr std::array device_names{
    AudioDevice::AudioDeviceName{"AudioStereoJackOutput"},
    AudioDevice::AudioDeviceName{"AudioBuiltInSpeakerOutput"},
    AudioDevice::AudioDeviceName{"AudioTvOutput"},
};

constexpr std::array output_device_names{
    AudioDevice::AudioDeviceName{"AudioBuiltInSpeakerOutput"},
    AudioDevice::AudioDeviceName{"AudioTvOutput"},
    AudioDevice::AudioDeviceName{"AudioExternalOutput"},
};

AudioDevice::AudioDevice(Core::System& system, const uint64_t applet_resource_user_id_,
                         const uint32_t revision)
    : audio{system.AudioCore().Audio()},
      applet_resource_user_id{applet_resource_user_id_}, user_revision{revision} {}

uint32_t AudioDevice::ListAudioDeviceName(std::span<AudioDeviceName> out_buffer) const {
    std::span<const AudioDeviceName> names{};

    if (CheckFeatureSupported(SupportTags::AudioUsbDeviceOutput, user_revision)) {
        names = usb_device_names;
    } else {
        names = device_names;
    }

    const uint32_t out_count{static_cast<uint32_t>(std::min(out_buffer.size(), names.size()))};
    for (uint32_t i = 0; i < out_count; i++) {
        out_buffer[i] = names[i];
    }
    return out_count;
}

uint32_t AudioDevice::ListAudioOutputDeviceName(std::span<AudioDeviceName> out_buffer) const {
    const uint32_t out_count{static_cast<uint32_t>(std::min(out_buffer.size(), output_device_names.size()))};

    for (uint32_t i = 0; i < out_count; i++) {
        out_buffer[i] = output_device_names[i];
    }
    return out_count;
}

void AudioDevice::SetDeviceVolumes(const float volume) {
    audio.SetDeviceVolume(volume);
}

float AudioDevice::GetDeviceVolume([[maybe_unused]] std::string_view name) const {
    return audio.DeviceVolume();
}

} // namespace AudioCore::Renderer
