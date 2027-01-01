// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include <cstdint>
#include "common/polyfill_thread.h"
#include "common/thread.h"

#include "core/hle/service/vi/vsync_manager.h"
#include "common/state_archive.h"

namespace Core {
class System;
}

namespace Core::Timing {
struct EventType;
}

namespace Service {
class Event;
}

namespace Service::VI {

class Container;
class DisplayList;

class Conductor {
public:
    explicit Conductor(Core::System& system, Container& container, DisplayList& displays);
    ~Conductor();

    void LinkVsyncEvent(uint64_t display_id, Event* event);
    void UnlinkVsyncEvent(uint64_t display_id, Event* event);

    // Whether the last image was composed. No other one starts while the emulated time is paused.
    bool IsIdle() const;
    void Serialize(Common::StateArchive & ar);

private:
    void RequestVsync();
    void ProcessVsync();
    void VsyncThread(std::stop_token token);
    int64_t ScheduleNextFrame();
    int64_t GetNextTicks() const;

private:
    Core::System& m_system;
    Container& m_container;
    std::unordered_map<uint64_t, VsyncManager> m_vsync_managers;
    std::mutex m_vsync_mutex;
    std::shared_ptr<Core::Timing::EventType> m_event;
    Common::Event m_signal;
    std::atomic<uint64_t> m_requested_vsyncs{0};
    std::atomic<uint64_t> m_finished_vsyncs{0};
    std::jthread m_thread;

private:
    std::atomic<int32_t> m_swap_interval{1};
    std::atomic<float> m_compose_speed_scale{1.0f};
};

} // namespace Service::VI
