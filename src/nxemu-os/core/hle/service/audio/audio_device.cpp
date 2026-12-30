// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/audio_core.h"
#include "module_common/log.h"
#include "yuzu_common/string_util.h"
#include "core/hle/service/audio/audio_device.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/save_state/archive.h"

namespace Service::Audio {
using namespace AudioCore::Renderer;

IAudioDevice::IAudioDevice(Core::System& system_, uint64_t applet_resource_user_id, uint32_t revision,
                           uint32_t device_num)
    : ServiceFramework{system_, "IAudioDevice"}, service_context{system_, "IAudioDevice"},
      impl{std::make_unique<AudioDevice>(system_, applet_resource_user_id, revision)},
      event{service_context.CreateEvent(fmt::format("IAudioDeviceEvent-{}", device_num))},
      notification_event{service_context.CreateEvent(
          fmt::format("IAudioDeviceNotification-{}", device_num))},
      // Switch 2 titles tag their revision 'REv' instead of 'REV'.
      switch2_caller{(revision & 0xFFFFFF) == 0x764552} {
    static const FunctionInfo functions[] = {
        {0, D<&IAudioDevice::ListAudioDeviceName>, "ListAudioDeviceName"},
        {1, D<&IAudioDevice::SetAudioDeviceOutputVolume>, "SetAudioDeviceOutputVolume"},
        {2, D<&IAudioDevice::GetAudioDeviceOutputVolume>, "GetAudioDeviceOutputVolume"},
        {3, D<&IAudioDevice::GetActiveAudioDeviceName>, "GetActiveAudioDeviceName"},
        {4, D<&IAudioDevice::QueryAudioDeviceSystemEvent>, "QueryAudioDeviceSystemEvent"},
        {5, D<&IAudioDevice::GetActiveChannelCount>, "GetActiveChannelCount"},
        {6, D<&IAudioDevice::ListAudioDeviceNameAuto>, "ListAudioDeviceNameAuto"},
        {7, D<&IAudioDevice::SetAudioDeviceOutputVolumeAuto>, "SetAudioDeviceOutputVolumeAuto"},
        {8, D<&IAudioDevice::GetAudioDeviceOutputVolumeAuto>, "GetAudioDeviceOutputVolumeAuto"},
        {10, D<&IAudioDevice::GetActiveAudioDeviceNameAuto>, "GetActiveAudioDeviceNameAuto"},
        {11, D<&IAudioDevice::QueryAudioDeviceInputEvent>, "QueryAudioDeviceInputEvent"},
        {12, D<&IAudioDevice::QueryAudioDeviceOutputEvent>, "QueryAudioDeviceOutputEvent"},
        {13, D<&IAudioDevice::GetActiveAudioDeviceName>, "GetActiveAudioOutputDeviceName"},
        {14, D<&IAudioDevice::ListAudioOutputDeviceName>, "ListAudioOutputDeviceName"},
        {15, D<&IAudioDevice::AcquireDeviceNotification>, "AcquireAudioInputDeviceNotification"},
        {16, D<&IAudioDevice::ReleaseDeviceNotification>, "ReleaseAudioInputDeviceNotification"},
        {17, D<&IAudioDevice::AcquireDeviceNotification>, "AcquireAudioOutputDeviceNotification"},
        {18, D<&IAudioDevice::ReleaseDeviceNotification>, "ReleaseAudioOutputDeviceNotification"},
        {19, D<&IAudioDevice::SetAudioDeviceOutputVolumeAutoTuneEnabled>, "SetAudioDeviceOutputVolumeAutoTuneEnabled"},
        {20, D<&IAudioDevice::IsAudioDeviceOutputVolumeAutoTuneEnabled>, "IsAudioDeviceOutputVolumeAutoTuneEnabled"},
        {21, D<&IAudioDevice::IsActiveOutputDeviceEstimatedLowLatency>, "IsActiveOutputDeviceEstimatedLowLatency"},
    };
    RegisterHandlers(functions);

    // Games read the active channel count again when this event fires, after the player
    // switches between surround and stereo.
    output_changed_event = Core::Timing::CreateEvent(
        fmt::format("IAudioDeviceOutputChanged-{}", device_num),
        [this](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            event->Signal();
            return std::nullopt;
        });
    output_listeners = system.AudioCore().GetOutputListeners();
    if (const auto listeners = output_listeners.lock()) {
        output_listener_id = listeners->Add([this] {
            system.CoreTiming().ScheduleEvent(std::chrono::nanoseconds{0}, output_changed_event);
        });
    }

    event->Signal();
}

IAudioDevice::~IAudioDevice() {
    if (const auto listeners = output_listeners.lock()) {
        listeners->Remove(output_listener_id);
    }
    system.CoreTiming().UnscheduleEvent(output_changed_event);
    service_context.CloseEvent(notification_event);
    service_context.CloseEvent(event);
}

Result IAudioDevice::ListAudioDeviceName(
    OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> out_names, Out<int32_t> out_count) {
    R_RETURN(this->ListAudioDeviceNameAuto(out_names, out_count));
}

Result IAudioDevice::SetAudioDeviceOutputVolume(
    InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> name, float volume) {
    R_RETURN(this->SetAudioDeviceOutputVolumeAuto(name, volume));
}

Result IAudioDevice::GetAudioDeviceOutputVolume(
    Out<float> out_volume, InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> name) {
    R_RETURN(this->GetAudioDeviceOutputVolumeAuto(out_volume, name));
}

Result IAudioDevice::GetActiveAudioDeviceName(
    OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> out_name) {
    R_RETURN(this->GetActiveAudioDeviceNameAuto(out_name));
}

Result IAudioDevice::ListAudioDeviceNameAuto(
    OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> out_names,
    Out<int32_t> out_count) {
    *out_count = impl->ListAudioDeviceName(out_names);

    std::string out{};
    for (int32_t i = 0; i < *out_count; i++) {
        std::string a{};
        uint32_t j = 0;
        while (out_names[i].name[j] != '\0') {
            a += out_names[i].name[j];
            j++;
        }
        out += "\n\t" + a;
    }

    LOG_DEBUG(Service_Audio, "called.\nNames={}", out);
    R_SUCCEED();
}

Result IAudioDevice::SetAudioDeviceOutputVolumeAuto(
    InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> name, float volume) {
    R_UNLESS(!name.empty(), Audio::ResultInsufficientBuffer);

    const std::string device_name = Common::StringFromBuffer(name[0].name);
    LOG_DEBUG(Service_Audio, "called. name={}, volume={}", device_name, volume);

    if (device_name == "AudioTvOutput") {
        impl->SetDeviceVolumes(volume);
    }

    R_SUCCEED();
}

Result IAudioDevice::GetAudioDeviceOutputVolumeAuto(
    Out<float> out_volume, InArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> name) {
    R_UNLESS(!name.empty(), Audio::ResultInsufficientBuffer);

    const std::string device_name = Common::StringFromBuffer(name[0].name);
    LOG_DEBUG(Service_Audio, "called. Name={}", device_name);

    *out_volume = 1.0f;
    if (device_name == "AudioTvOutput") {
        *out_volume = impl->GetDeviceVolume(device_name);
    }

    R_SUCCEED();
}

Result IAudioDevice::GetActiveAudioDeviceNameAuto(
    OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcAutoSelect> out_name) {
    R_UNLESS(!out_name.empty(), Audio::ResultInsufficientBuffer);
    out_name[0] = AudioDevice::AudioDeviceName("AudioTvOutput");
    LOG_DEBUG(Service_Audio, "(STUBBED) called");
    R_SUCCEED();
}

Result IAudioDevice::QueryAudioDeviceSystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event) {
    LOG_DEBUG(Service_Audio, "(STUBBED) called");
    event->Signal();
    *out_event = &event->GetReadableEvent();
    R_SUCCEED();
}

Result IAudioDevice::QueryAudioDeviceInputEvent(OutCopyHandle<Kernel::KReadableEvent> out_event) {
    LOG_DEBUG(Service_Audio, "(STUBBED) called");
    *out_event = &event->GetReadableEvent();
    R_SUCCEED();
}

Result IAudioDevice::QueryAudioDeviceOutputEvent(OutCopyHandle<Kernel::KReadableEvent> out_event) {
    LOG_DEBUG(Service_Audio, "called");
    *out_event = &event->GetReadableEvent();
    R_SUCCEED();
}

Result IAudioDevice::GetActiveChannelCount(Out<uint32_t> out_active_channel_count) {
    *out_active_channel_count = system.AudioCore().Audio().GuestChannels();
    LOG_DEBUG(Service_Audio, "called. Channels={}", *out_active_channel_count);
    R_SUCCEED();
}

Result IAudioDevice::ListAudioOutputDeviceName(
    OutArray<AudioDevice::AudioDeviceName, BufferAttr_HipcMapAlias> out_names, Out<int32_t> out_count) {
    *out_count = impl->ListAudioOutputDeviceName(out_names);

    std::string out{};
    for (int32_t i = 0; i < *out_count; i++) {
        std::string a{};
        uint32_t j = 0;
        while (out_names[i].name[j] != '\0') {
            a += out_names[i].name[j];
            j++;
        }
        out += "\n\t" + a;
    }

    LOG_DEBUG(Service_Audio, "called.\nNames={}", out);
    R_SUCCEED();
}

// 15-18 (17.0.0+): device notifications. The Switch 1 only returns an error; Switch 2 titles
// need an event, which never fires as the emulated device set does not change.
Result IAudioDevice::AcquireDeviceNotification(OutCopyHandle<Kernel::KReadableEvent> out_event,
                                               uint64_t device) {
    LOG_DEBUG(Service_Audio, "called, device={:#x}", device);
    R_UNLESS(switch2_caller, ResultNotSupported);
    *out_event = &notification_event->GetReadableEvent();
    R_SUCCEED();
}

Result IAudioDevice::ReleaseDeviceNotification(uint64_t device) {
    LOG_DEBUG(Service_Audio, "called, device={:#x}", device);
    R_UNLESS(switch2_caller, ResultNotSupported);
    R_SUCCEED();
}

// 21.0.0+: true only for a low latency output, which the emulated devices are not.
Result IAudioDevice::IsActiveOutputDeviceEstimatedLowLatency(Out<bool> out_low_latency) {
    *out_low_latency = false;
    R_SUCCEED();
}

Result IAudioDevice::SetAudioDeviceOutputVolumeAutoTuneEnabled(bool enabled) {
    LOG_WARNING(Service_Audio, "(STUBBED) called, enabled={}", enabled);
    R_SUCCEED();
}

Result IAudioDevice::IsAudioDeviceOutputVolumeAutoTuneEnabled(Out<bool> out_enabled) {
    LOG_WARNING(Service_Audio, "(STUBBED) called");
    *out_enabled = false;
    R_SUCCEED();
}

void IAudioDevice::Serialize(SaveState::Archive& ar) {
    ar.Own(*event);
    ar.Own(*notification_event);
    IAudio& audio = system.AudioCore().Audio();
    float volume = audio.DeviceVolume();
    ar(volume);
    if (ar.IsLoading()) {
        audio.SetDeviceVolume(volume);
    }
}

} // namespace Service::Audio
