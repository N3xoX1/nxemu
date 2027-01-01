// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/audio/renderer/audio_renderer.h"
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

class IAudioRenderer final : public ServiceFramework<IAudioRenderer> {
public:
    explicit IAudioRenderer(Core::System& system_, std::shared_ptr<AudioCore::Renderer::Manager> manager_,
                            AudioCore::AudioRendererParameterInternal& params,
                            Kernel::KTransferMemory* transfer_memory, uint64_t transfer_memory_size,
                            Kernel::KProcess* process_handle_, uint64_t applet_resource_user_id,
                            int32_t session_id);
    ~IAudioRenderer() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result GetSampleRate(Out<uint32_t> out_sample_rate);
    Result GetSampleCount(Out<uint32_t> out_sample_count);
    Result GetState(Out<uint32_t> out_state);
    Result GetMixBufferCount(Out<uint32_t> out_mix_buffer_count);
    Result RequestUpdate(OutBuffer<BufferAttr_HipcMapAlias> out_buffer,
                         OutBuffer<BufferAttr_HipcMapAlias> out_performance_buffer,
                         InBuffer<BufferAttr_HipcMapAlias> input);
    Result RequestUpdateAuto(OutBuffer<BufferAttr_HipcAutoSelect> out_buffer,
                             OutBuffer<BufferAttr_HipcAutoSelect> out_performance_buffer,
                             InBuffer<BufferAttr_HipcAutoSelect> input);
    Result Start();
    Result Stop();
    Result QuerySystemEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result SetRenderingTimeLimit(uint32_t rendering_time_limit);
    Result GetRenderingTimeLimit(Out<uint32_t> out_rendering_time_limit);
    Result SetVoiceDropParameter(float voice_drop_parameter);
    Result GetVoiceDropParameter(Out<float> out_voice_drop_parameter);
    Result SetAsyncMemoryPoolControlEnabled(bool enabled);

    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* rendered_event;
    // Shared so the manager outlives every renderer it handed out, whatever the closing order.
    std::shared_ptr<AudioCore::Renderer::Manager> manager;
    std::unique_ptr<AudioCore::Renderer::Renderer> impl;
    Kernel::KProcess* process_handle;
    Common::ScratchBuffer<uint8_t> output_buffer;
    Common::ScratchBuffer<uint8_t> performance_buffer;
};

} // namespace Service::Audio
