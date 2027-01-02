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
    void RequestEarlyFrame();
    void ProcessVsync();
    void VsyncThread(std::stop_token token);
    int64_t ScheduleNextFrame(bool* out_normal_speed = nullptr);
    int64_t GetNextTicks(bool* out_normal_speed = nullptr) const;

    /// Finds when the next frame can be shown, before the refresh that acquires it
    void ScheduleEarlyFrame();
    void ShowEarlyFrame();

private:
    Core::System& m_system;
    Container& m_container;
    std::unordered_map<uint64_t, VsyncManager> m_vsync_managers;
    std::mutex m_vsync_mutex;
    std::shared_ptr<Core::Timing::EventType> m_event;
    Common::Event m_signal;
    /// Refreshes and early frames
    std::atomic<uint64_t> m_requests{0};
    std::atomic<uint64_t> m_finished_requests{0};
    std::jthread m_thread;

private:
    std::atomic<int32_t> m_swap_interval{1};
    std::atomic<float> m_compose_speed_scale{1.0f};

private:
    std::shared_ptr<Core::Timing::EventType> m_early_event;
    std::atomic<bool> m_refresh_due{};
    std::atomic<bool> m_early_due{};
    /// Which frame the early event shows, 0 for none. Only the thread uses it.
    int32_t m_early_depth{};
    /// The last refresh in the time of CoreTiming and of the host, and how long it lasts. No
    /// duration when the frames cannot be shown early.
    std::atomic<int64_t> m_refresh_time{};
    std::atomic<int64_t> m_refresh_host_time{};
    std::atomic<int64_t> m_refresh_duration{};
};

} // namespace Service::VI
