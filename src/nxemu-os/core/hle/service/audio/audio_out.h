// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/audio_out_manager.h"
#include "core/audio/out/audio_out_system.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

namespace Kernel {
class KReadableEvent;
}

namespace Service::Audio {

class IAudioOut : public ServiceFramework<IAudioOut> {
public:
    explicit IAudioOut(Core::System& system_, std::shared_ptr<AudioCore::AudioOut::Manager> manager,
                       size_t session_id, const std::string& device_name,
                       const AudioCore::AudioOut::AudioOutParameter& in_params,
                       Kernel::KProcess* handle, uint64_t applet_resource_user_id);
    ~IAudioOut() override;

    std::shared_ptr<AudioCore::AudioOut::Out> GetImpl() {
        return impl;
    }

    Result GetAudioOutState(Out<uint32_t> out_state);
    Result Start();
    Result Stop();
    Result AppendAudioOutBuffer(
        InArray<AudioCore::AudioOut::AudioOutBuffer, BufferAttr_HipcMapAlias> audio_out_buffer,
        uint64_t buffer_client_ptr);
    Result AppendAudioOutBufferAuto(
        InArray<AudioCore::AudioOut::AudioOutBuffer, BufferAttr_HipcAutoSelect> audio_out_buffer,
        uint64_t buffer_client_ptr);
    Result RegisterBufferEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result GetReleasedAudioOutBuffers(OutArray<uint64_t, BufferAttr_HipcMapAlias> out_audio_buffer,
                                      Out<uint32_t> out_count);
    Result GetReleasedAudioOutBuffersAuto(OutArray<uint64_t, BufferAttr_HipcAutoSelect> out_audio_buffer,
                                          Out<uint32_t> out_count);
    Result ContainsAudioOutBuffer(Out<bool> out_contains_buffer, uint64_t buffer_client_ptr);
    Result GetAudioOutBufferCount(Out<uint32_t> out_buffer_count);
    Result GetAudioOutPlayedSampleCount(Out<uint64_t> out_played_sample_count);
    Result FlushAudioOutBuffers(Out<bool> out_flushed);
    Result SetAudioOutVolume(float volume);
    Result GetAudioOutVolume(Out<float> out_volume);

    void Serialize(SaveState::Archive& ar);

private:
    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* event;
    Kernel::KProcess* process;
    std::shared_ptr<AudioCore::AudioOut::Manager> owner;
    std::shared_ptr<AudioCore::AudioOut::Out> impl;
};

} // namespace Service::Audio
