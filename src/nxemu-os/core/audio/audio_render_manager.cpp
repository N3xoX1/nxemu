// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/audio_render_manager.h"
#include "core/audio/common/audio_renderer_parameter.h"
#include "core/audio/common/feature_support.h"
#include "core/core.h"

namespace AudioCore::Renderer {

Manager::Manager(Core::System& system_)
    : system{system_}, system_manager{std::make_unique<SystemManager>(system)} {
    std::iota(session_ids.begin(), session_ids.end(), 0);
}

Manager::~Manager() {
    Stop();
}

void Manager::Stop() {
    system_manager->Stop();
}

SystemManager& Manager::GetSystemManager() {
    return *system_manager;
}

Result Manager::GetWorkBufferSize(const AudioRendererParameterInternal& params,
                                  uint64_t& out_count) const {
    if (!CheckValidRevision(params.revision)) {
        LOG_ERROR(Service_Audio, "Audio renderer revision {} is newer than {}",
                  GetRevisionNum(params.revision), MaxAcceptedRevision);
        return Service::Audio::ResultInvalidRevision;
    }

    out_count = System::GetWorkBufferSize(params);

    return ResultSuccess;
}

int32_t Manager::GetSessionId() {
    std::scoped_lock l{session_lock};
    auto session_id{session_ids[session_count]};

    if (session_id == -1) {
        return -1;
    }

    session_ids[session_count] = -1;
    session_count++;
    return session_id;
}

void Manager::ReleaseSessionId(const int32_t session_id) {
    std::scoped_lock l{session_lock};
    session_ids[--session_count] = session_id;
}

uint32_t Manager::GetSessionCount() const {
    std::scoped_lock l{session_lock};
    return session_count;
}

bool Manager::AddSystem(System& system_) {
    return system_manager->Add(system_);
}

bool Manager::RemoveSystem(System& system_) {
    return system_manager->Remove(system_);
}

} // namespace AudioCore::Renderer
