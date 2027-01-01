// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/in/audio_in.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

namespace Service::Audio {

class IAudioIn final : public ServiceFramework<IAudioIn> {
public:
    explicit IAudioIn(Core::System& system_, std::shared_ptr<AudioCore::AudioIn::Manager> manager,
                      size_t session_id, const std::string& device_name,
                      const AudioCore::AudioIn::AudioInParameter& in_params,
                      Kernel::KProcess* handle, uint64_t applet_resource_user_id);
    ~IAudioIn() override;

    std::shared_ptr<AudioCore::AudioIn::In> GetImpl() {
        return impl;
    }

    Result GetAudioInState(Out<uint32_t> out_state);
    Result Start();
    Result Stop();
    Result AppendAudioInBuffer(
        InArray<AudioCore::AudioIn::AudioInBuffer, BufferAttr_HipcMapAlias> buffer,
        uint64_t buffer_client_ptr);
    Result AppendAudioInBufferAuto(
        InArray<AudioCore::AudioIn::AudioInBuffer, BufferAttr_HipcAutoSelect> buffer,
        uint64_t buffer_client_ptr);
    Result RegisterBufferEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetReleasedAudioInBuffers(OutArray<uint64_t, BufferAttr_HipcMapAlias> out_audio_buffer,
                                     Out<uint32_t> out_count);
    Result GetReleasedAudioInBuffersAuto(OutArray<uint64_t, BufferAttr_HipcAutoSelect> out_audio_buffer,
                                         Out<uint32_t> out_count);
    Result ContainsAudioInBuffer(Out<bool> out_contains_buffer, uint64_t buffer_client_ptr);
    Result GetAudioInBufferCount(Out<uint32_t> out_buffer_count);
    Result SetDeviceGain(float device_gain);
    Result GetDeviceGain(Out<float> out_device_gain);
    Result FlushAudioInBuffers(Out<bool> out_flushed);

    void Serialize(SaveState::Archive& ar);

private:
    Kernel::KProcess* process;
    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* event;
    std::shared_ptr<AudioCore::AudioIn::Manager> owner;
    std::shared_ptr<AudioCore::AudioIn::In> impl;
    Common::ScratchBuffer<uint64_t> released_buffer;
};

} // namespace Service::Audio
