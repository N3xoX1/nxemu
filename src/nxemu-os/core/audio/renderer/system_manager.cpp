// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>

#include "core/audio/audio_core.h"
#include "core/audio/renderer/system_manager.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "module_common/log.h"

namespace AudioCore::Renderer {

SystemManager::SystemManager(Core::System& core_)
    : core{core_}, audio_renderer{core.AudioCore().Audio().Renderer()} {}

SystemManager::~SystemManager() {
    Stop();
}

void SystemManager::InitializeUnsafe() {
    if (!active) {
        active = true;
        audio_renderer.Start();
        thread = std::jthread([this](std::stop_token stop_token) { ThreadFunc(stop_token); });
    }
}

void SystemManager::Stop() {
    if (!active) {
        return;
    }
    active = false;
    thread.request_stop();
    thread.join();
    audio_renderer.Stop();
}

bool SystemManager::Add(System& system_) {
    std::scoped_lock l2{mutex2};

    if (systems.size() + 1 > MaxRendererSessions) {
        LOG_ERROR(Service_Audio, "Maximum AudioRenderer Systems active, cannot add more!");
        return false;
    }

    {
        std::scoped_lock l{mutex1};
        if (systems.empty()) {
            InitializeUnsafe();
        }
    }

    systems.push_back(&system_);
    return true;
}

bool SystemManager::Remove(System& system_) {
    std::scoped_lock l2{mutex2};

    {
        std::scoped_lock l{mutex1};
        if (systems.remove(&system_) == 0) {
            LOG_ERROR(Service_Audio,
                      "Failed to remove a render system, it was not found in the list!");
            return false;
        }
    }

    if (systems.empty()) {
        Stop();
    }
    return true;
}

void SystemManager::ThreadFunc(std::stop_token stop_token) {
    static constexpr char name[]{"AudioRenderSystemManager"};
    Common::SetCurrentThreadName(name);
    Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
    while (active && !stop_token.stop_requested()) {
        {
            std::unique_lock l{frame_mutex};
            if (!frame_changed.wait(l, stop_token, [this] { return holds == 0; })) {
                break;
            }
            in_frame = true;
        }
        {
            std::scoped_lock l{mutex1};
                        
            for (auto system : systems) {
                system->SendCommandToDsp();
            }
        }

        audio_renderer.Signal();
        audio_renderer.Wait();
        {
            std::scoped_lock l{frame_mutex};
            in_frame = false;
        }
        frame_changed.notify_all();
    }
}

SystemManager::Hold::Hold(SystemManager& manager_) : manager{manager_} {
    std::unique_lock l{manager.frame_mutex};
    ++manager.holds;
    manager.frame_changed.wait(l, [this] { return !manager.in_frame; });
}

SystemManager::Hold::~Hold() {
    {
        std::scoped_lock l{manager.frame_mutex};
        --manager.holds;
    }
    manager.frame_changed.notify_all();
}

} // namespace AudioCore::Renderer
