// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/audio_render_manager.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

namespace Service::Audio {

class IAudioDevice;
class IAudioRenderer;

class IAudioRendererManager final : public ServiceFramework<IAudioRendererManager> {
public:
    explicit IAudioRendererManager(Core::System& system_);
    ~IAudioRendererManager() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result OpenAudioRenderer(Out<SharedPointer<IAudioRenderer>> out_audio_renderer,
                             AudioCore::AudioRendererParameterInternal parameter,
                             InCopyHandle<Kernel::KTransferMemory> tmem_handle, uint64_t tmem_size,
                             InCopyHandle<Kernel::KProcess> process_handle,
                             ClientAppletResourceUserId aruid);
    Result GetWorkBufferSize(Out<uint64_t> out_size,
                             AudioCore::AudioRendererParameterInternal parameter);
    Result GetAudioDeviceService(Out<SharedPointer<IAudioDevice>> out_audio_device,
                                 ClientAppletResourceUserId aruid);
    Result GetAudioDeviceServiceWithRevisionInfo(Out<SharedPointer<IAudioDevice>> out_audio_device,
                                                 uint32_t revision, ClientAppletResourceUserId aruid);

    std::shared_ptr<AudioCore::Renderer::Manager> impl;
    uint32_t num_audio_devices{0};
};

} // namespace Service::Audio
