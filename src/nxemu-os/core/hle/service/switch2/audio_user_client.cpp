// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/core.h"
#include "core/hle/service/audio/audio_in_manager.h"
#include "core/hle/service/audio/audio_out_manager.h"
#include "core/hle/service/audio/audio_renderer_manager.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/switch2/audio_user_client.h"

namespace Service::Switch2 {

IAudioUserClient::IAudioUserClient(Core::System& system_)
    : ServiceFramework{system_, "aud:u"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, &IAudioUserClient::GetAudioInManager, "GetAudioInManager"},
        {1, &IAudioUserClient::GetAudioOutManager, "GetAudioOutManager"},
        {2, &IAudioUserClient::GetAudioRendererManager, "GetAudioRendererManager"},
    };
    // clang-format on

    RegisterHandlers(functions);
}

IAudioUserClient::~IAudioUserClient() = default;

// The registered instance must be shared: AudioManager only signals buffer releases to the first
// manager that registers a callback, so sessions of a second manager would never release buffers.
template <typename T>
void IAudioUserClient::PushRegisteredManager(HLERequestContext& ctx, const char* service_name) {
    auto manager = system.ServiceManager().GetService<T>(service_name, true);
    if (!manager) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultUnknown);
        return;
    }
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface(std::move(manager));
}

void IAudioUserClient::GetAudioInManager(HLERequestContext& ctx) {
    PushRegisteredManager<Audio::IAudioInManager>(ctx, "audin:u");
}

void IAudioUserClient::GetAudioOutManager(HLERequestContext& ctx) {
    PushRegisteredManager<Audio::IAudioOutManager>(ctx, "audout:u");
}

void IAudioUserClient::GetAudioRendererManager(HLERequestContext& ctx) {
    PushRegisteredManager<Audio::IAudioRendererManager>(ctx, "audren:u");
}

} // namespace Service::Switch2
