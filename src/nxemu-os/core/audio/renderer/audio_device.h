// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

#include <nxemu-module-spec/audio.h>

#include "core/audio/audio_render_manager.h"

namespace Core {
class System;
}

namespace AudioCore {
namespace Renderer {
/**
 * An interface to an output audio device available to the Switch.
 */
class AudioDevice {
public:
    struct AudioDeviceName {
        std::array<char, 0x100> name{};

        constexpr AudioDeviceName(std::string_view name_) {
            name_.copy(name.data(), name.size() - 1);
        }
    };

    explicit AudioDevice(Core::System& system, uint64_t applet_resource_user_id, uint32_t revision);

    /**
     * Get a list of the available output devices.
     *
     * @param out_buffer - Output buffer to write the available device names.
     * @return Number of device names written.
     */
    uint32_t ListAudioDeviceName(std::span<AudioDeviceName> out_buffer) const;

    /**
     * Get a list of the available output devices.
     * Different to above somehow...
     *
     * @param out_buffer - Output buffer to write the available device names.
     * @return Number of device names written.
     */
    uint32_t ListAudioOutputDeviceName(std::span<AudioDeviceName> out_buffer) const;

    /**
     * Set the volume of all streams in the backend sink.
     *
     * @param volume - Volume to set.
     */
    void SetDeviceVolumes(float volume);

    /**
     * Get the volume for a given device name.
     * Note: This is not fully implemented, we only assume 1 device for all streams.
     *
     * @param name - Name of the device to check. Unused.
     * @return Volume of the device.
     */
    float GetDeviceVolume(std::string_view name) const;

private:
    IAudio& audio;
    /// Resource id this device is used for
    const uint64_t applet_resource_user_id;
    /// User audio renderer revision
    const uint32_t user_revision;
};

} // namespace Renderer
} // namespace AudioCore
