// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/service.h"

namespace Service::Switch2 {

// aud:u, the audio entry point of Switch 2 applications (nn::audio::CreateUserClientSessionByHipc).
// It hands out the Switch 1 audio managers.
class IAudioUserClient final : public ServiceFramework<IAudioUserClient> {
public:
    explicit IAudioUserClient(Core::System& system_);
    ~IAudioUserClient() override;

private:
    template <typename T>
    void PushRegisteredManager(HLERequestContext& ctx, const char* service_name);

    void GetAudioInManager(HLERequestContext& ctx);
    void GetAudioOutManager(HLERequestContext& ctx);
    void GetAudioRendererManager(HLERequestContext& ctx);
};

} // namespace Service::Switch2
