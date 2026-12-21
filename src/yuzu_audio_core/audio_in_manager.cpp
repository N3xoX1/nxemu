// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_audio_core/audio_in_manager.h"
#include "core/core.h"
#include "core/hle/service/audio/errors.h"
#include "yuzu_audio_core/audio_core.h"
#include "yuzu_audio_core/audio_manager.h"
#include "yuzu_audio_core/in/audio_in.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore::AudioIn
{

Manager::Manager(Core::System & system_) :
    system{system_}
{
    std::iota(session_ids.begin(), session_ids.end(), 0);
    num_free_sessions = MaxInSessions;
}

Manager::~Manager() {
    if (auto manager = registered_audio_manager.lock()) {
        manager->ClearInManager(this);
    }
}

Result Manager::AcquireSessionId(size_t & session_id)
{
    if (num_free_sessions == 0)
    {
        LOG_ERROR(Service_Audio, "All 4 AudioIn sessions are in use, cannot create any more");
        return Service::Audio::ResultOutOfSessions;
    }
    session_id = session_ids[next_session_id];
    next_session_id = (next_session_id + 1) % MaxInSessions;
    num_free_sessions--;
    return ResultSuccess;
}

void Manager::ReleaseSessionId(const size_t session_id)
{
    std::scoped_lock l{mutex};
    LOG_DEBUG(Service_Audio, "Freeing AudioIn session {}", session_id);
    session_ids[free_session_id] = session_id;
    num_free_sessions++;
    free_session_id = (free_session_id + 1) % MaxInSessions;
    sessions[session_id].reset();
    applet_resource_user_ids[session_id] = 0;
}

Result Manager::LinkToManager()
{
    std::scoped_lock l{mutex};
    if (!linked_to_manager)
    {
        auto manager = system.AudioCore().GetAudioManagerWeak().lock();
        if (!manager) {
            return Service::Audio::ResultOperationFailed;
        }
        // Keep no raw manager pointer in the audio thread's callback.
        const Result result = manager->SetInManager([self = weak_from_this()] {
            if (auto owner = self.lock()) {
                owner->BufferReleaseAndRegister();
            }
        }, this);
        if (result.IsError()) {
            return result;
        }
        registered_audio_manager = manager;
        linked_to_manager = true;
    }

    return ResultSuccess;
}

void Manager::Start()
{
    if (sessions_started)
    {
        return;
    }

    std::scoped_lock l{mutex};
    for (auto & session : sessions)
    {
        if (session)
        {
            session->StartSession();
        }
    }

    sessions_started = true;
}

void Manager::BufferReleaseAndRegister()
{
    std::scoped_lock l{mutex};
    for (auto & session : sessions)
    {
        if (session != nullptr)
        {
            session->ReleaseAndRegisterBuffers();
        }
    }
}

u32 Manager::GetDeviceNames(std::span<Renderer::AudioDevice::AudioDeviceName> names,
                            [[maybe_unused]] const bool filter)
{
    std::scoped_lock l{mutex};

    LinkToManager();

    IAudio & audio = system.AudioCore().Audio();
    bool has_input_device = false;
    audio.GetDeviceListForSink(audio.SelectedSinkId(), true, [](const char *, void * user_data) { *static_cast<bool *>(user_data) = true; }, &has_input_device);
    if (has_input_device && !names.empty())
    {
        names[0] = Renderer::AudioDevice::AudioDeviceName("Uac");
        return 1;
    }
    return 0;
}

} // namespace AudioCore::AudioIn
