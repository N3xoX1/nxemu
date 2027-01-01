// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/audio_render_manager.h"
#include "core/audio/common/audio_renderer_parameter.h"
#include "core/audio/renderer/audio_renderer.h"
#include "core/audio/renderer/system_manager.h"
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/service/audio/errors.h"
#include "module_common/log.h"

namespace AudioCore::Renderer {

Renderer::Renderer(Core::System& system_, Manager& manager_, Kernel::KEvent* rendered_event)
    : core{system_}, manager{manager_}, system{system_, rendered_event} {}

Result Renderer::Initialize(const AudioRendererParameterInternal& params,
                            Kernel::KTransferMemory* transfer_memory,
                            const uint64_t transfer_memory_size, Kernel::KProcess* process_handle,
                            const uint64_t applet_resource_user_id, const int32_t session_id_) {
    // A refused open has to give back its own session too.
    session_id = session_id_;
    if (params.execution_mode == ExecutionMode::Auto) {
        if (!manager.AddSystem(system)) {
            LOG_ERROR(Service_Audio,
                      "Both Audio Render sessions are in use, cannot create any more");
            return Service::Audio::ResultOutOfSessions;
        }
        system_registered = true;
    }

    initialized = true;
    system.Initialize(params, transfer_memory, transfer_memory_size, process_handle,
                      applet_resource_user_id, session_id);

    return ResultSuccess;
}

void Renderer::Finalize() {
    system.Finalize();

    if (system_registered) {
        manager.RemoveSystem(system);
        system_registered = false;
    }
    {
        const SystemManager::Hold hold{manager.GetSystemManager()};
        system.ReleaseEffects();
    }

    manager.ReleaseSessionId(session_id);
}

System& Renderer::GetSystem() {
    return system;
}

void Renderer::Start() {
    system.Start();
}

void Renderer::Stop() {
    system.Stop();
}

Result Renderer::RequestUpdate(std::span<const uint8_t> input, std::span<uint8_t> performance,
                               std::span<uint8_t> output) {
    return system.Update(input, performance, output);
}

void Renderer::Serialize(Common::StateArchive& ar) {
    const SystemManager::Hold hold{manager.GetSystemManager()};
    system.Serialize(ar);
}

} // namespace AudioCore::Renderer
