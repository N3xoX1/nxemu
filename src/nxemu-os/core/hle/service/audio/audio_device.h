// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "core/audio/renderer/audio_device.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

namespace AudioCore {
class OutputListeners;
}

namespace Core::Timing {
struct EventType;
}

namespace Kernel {
class KReadableEvent;
}

namespace Service::Audio {

using AudioCore::Renderer::AudioDevice;

class IAudioDevice final : public ServiceFramework<IAudioDevice> {

public:
    explicit IAudioDevice(Core::System& system_, uint64_t applet_resource_user_id, uint32_t revision,
                          uint32_t device_num);
    ~IAudioDevice() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result ListAudioDeviceName(
        OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> out_names,
        Out<int32_t> out_count);
    Result SetAudioDeviceOutputVolume(
        InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> name, float volume);
    Result GetAudioDeviceOutputVolume(
        Out<float> out_volume, InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> name);
    Result GetActiveAudioDeviceName(
        OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> out_name);
    Result ListAudioDeviceNameAuto(
        OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> out_names,
        Out<int32_t> out_count);
    Result SetAudioDeviceOutputVolumeAuto(
        InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> name, float volume);
    Result GetAudioDeviceOutputVolumeAuto(
        Out<float> out_volume, InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> name);
    Result GetActiveAudioDeviceNameAuto(
        OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> out_name);
    Result QueryAudioDeviceSystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result QueryAudioDeviceInputEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result QueryAudioDeviceOutputEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetActiveChannelCount(Out<uint32_t> out_active_channel_count);
    Result ListAudioOutputDeviceName(
        OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> out_names,
        Out<int32_t> out_count);
    Result SetAudioDeviceOutputVolumeAutoTuneEnabled(bool enabled);
    Result IsAudioDeviceOutputVolumeAutoTuneEnabled(Out<bool> out_enabled);
    Result AcquireDeviceNotification(OutCopyHandle<Kernel::KReadableEvent> out_event, uint64_t device);
    Result ReleaseDeviceNotification(uint64_t device);
    Result IsActiveOutputDeviceEstimatedLowLatency(Out<bool> out_low_latency);

    KernelHelpers::ServiceContext service_context;
    std::unique_ptr<AudioCore::Renderer::AudioDevice> impl;
    Kernel::KEvent* event;
    /// Signals event on the timing thread, which may touch kernel objects
    std::shared_ptr<Core::Timing::EventType> output_changed_event;
    std::weak_ptr<AudioCore::OutputListeners> output_listeners;
    uint64_t output_listener_id{};
    Kernel::KEvent* notification_event;
    bool switch2_caller;
};

} // namespace Service::Audio
