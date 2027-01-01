// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/audio_in_manager.h"
#include "core/audio/in/audio_in_system.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

namespace Service::Audio {

using AudioDeviceName = AudioCore::Renderer::AudioDevice::AudioDeviceName;
using Protocol = std::array<uint32_t, 2>;

class IAudioIn;

class IAudioInManager final : public ServiceFramework<IAudioInManager> {
public:
    explicit IAudioInManager(Core::System& system_);
    ~IAudioInManager() override;

    // It has nothing that changes after it is made.
    void Serialize(SaveState::Archive&) {}

private:
    Result ListAudioIns(OutArray<AudioDeviceName, BufferAttr_HipcMapAlias> out_audio_ins,
                        Out<uint32_t> out_count);
    Result OpenAudioIn(Out<AudioCore::AudioIn::AudioInParameterInternal> out_parameter_internal,
                       Out<SharedPointer<IAudioIn>> out_audio_in,
                       OutArray<AudioDeviceName, BufferAttr_HipcMapAlias> out_name,
                       InArray<AudioDeviceName, BufferAttr_HipcMapAlias> name,
                       AudioCore::AudioIn::AudioInParameter parameter,
                       InCopyHandle<Kernel::KProcess> process_handle,
                       ClientAppletResourceUserId aruid);

    Result ListAudioInsAuto(OutArray<AudioDeviceName, BufferAttr_HipcAutoSelect> out_audio_ins,
                            Out<uint32_t> out_count);
    Result OpenAudioInAuto(Out<AudioCore::AudioIn::AudioInParameterInternal> out_parameter_internal,
                           Out<SharedPointer<IAudioIn>> out_audio_in,
                           OutArray<AudioDeviceName, BufferAttr_HipcAutoSelect> out_name,
                           InArray<AudioDeviceName, BufferAttr_HipcAutoSelect> name,
                           AudioCore::AudioIn::AudioInParameter parameter,
                           InCopyHandle<Kernel::KProcess> process_handle,
                           ClientAppletResourceUserId aruid);

    Result ListAudioInsAutoFiltered(
        OutArray<AudioDeviceName, BufferAttr_HipcAutoSelect> out_audio_ins, Out<uint32_t> out_count);
    Result OpenAudioInProtocolSpecified(
        Out<AudioCore::AudioIn::AudioInParameterInternal> out_parameter_internal,
        Out<SharedPointer<IAudioIn>> out_audio_in,
        OutArray<AudioDeviceName, BufferAttr_HipcAutoSelect> out_name,
        InArray<AudioDeviceName, BufferAttr_HipcAutoSelect> name, Protocol protocol,
        AudioCore::AudioIn::AudioInParameter parameter,
        InCopyHandle<Kernel::KProcess> process_handle, ClientAppletResourceUserId aruid);

    std::shared_ptr<AudioCore::AudioIn::Manager> impl;
};

} // namespace Service::Audio
