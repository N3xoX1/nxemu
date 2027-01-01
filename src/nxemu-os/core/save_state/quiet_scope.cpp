// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/quiet_scope.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "common/state_archive.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/vi/container.h"
#include "core/hle/service/vi/manager_root_service.h"
#include "core/save_state/origin.h"
#include "module_common/log.h"
#include <nxemu-module-spec/video.h>

namespace SaveState
{

namespace
{
constexpr std::chrono::seconds Timeout{3};
constexpr std::chrono::microseconds PollInterval{200};
constexpr std::uint32_t GpuTimeoutMs = 100;
} // namespace

const char * QuietScope::WhatIsBusy() const
{
    StopPoint & stop_point = m_system.ApplicationProcess()->SaveStateStopPoint();
    if (!stop_point.AllHeld())
    {
        return "the processor";
    }
    const std::set<Service::ServerManager *> servers = m_system.Origins().Servers();
    if (!std::ranges::all_of(servers, [](Service::ServerManager * server) { return server->IsIdle(); }))
    {
        return "a system service";
    }
    // A request that has just ended lets its thread go on.
    if (!stop_point.AllHeld())
    {
        return "the processor";
    }
    return nullptr;
}

const char * QuietScope::WhatIsBusyAtRest() const
{
    if (!m_display->IsIdle())
    {
        return "the screen";
    }
    if (!m_system.GetVideo().WaitGpuIdle(GpuTimeoutMs))
    {
        return "the graphics";
    }
    return WhatIsBusy();
}

QuietScope::QuietScope(Core::System & system) :
    m_system(system),
    m_display(system.ServiceManager().GetService<Service::VI::IManagerRootService>("vi:m", true)->GetContainer()),
    m_was_paused(system.IsPaused())
{
    if (m_was_paused)
    {
        // A pause stops the threads anywhere, also inside a request. They go on to the next stop point.
        m_system.Run();
    }
    StopPoint & stop_point = m_system.ApplicationProcess()->SaveStateStopPoint();
    stop_point.Close();
    // A request may need the time to pass before it ends. So the time stops last, and something may still
    // have started in between.
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + Timeout;
    const char * busy = nullptr;
    while (std::chrono::steady_clock::now() < end)
    {
        busy = WhatIsBusy();
        if (!busy)
        {
            Stop(true);
            busy = WhatIsBusyAtRest();
            if (!busy)
            {
                return;
            }
            Stop(false);
        }
        std::this_thread::sleep_for(PollInterval);
    }
    LogBusy();
    stop_point.Open();
    PauseAgain();
    throw Common::StateError(std::string("The game is busy (") + busy + "). Try again in a moment.");
}

void QuietScope::LogBusy() const
{
    m_system.ApplicationProcess()->SaveStateStopPoint().LogRunning();
    std::ranges::for_each(m_system.Origins().Servers(), &Service::ServerManager::LogRequests);
}

QuietScope::~QuietScope()
{
    Stop(false);
    m_system.ApplicationProcess()->SaveStateStopPoint().Open();
    PauseAgain();
}

void QuietScope::Stop(bool is_stopped)
{
    m_system.CoreTiming().SyncPause(is_stopped);
    for (Service::ServerManager * const server : m_system.Origins().Servers())
    {
        server->HoldDeferrals(is_stopped);
    }
}

void QuietScope::PauseAgain()
{
    if (m_was_paused)
    {
        m_system.Pause();
    }
}

void QuietScope::Settle()
{
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + Timeout;
    while (const char * const busy = WhatIsBusyAtRest())
    {
        if (std::chrono::steady_clock::now() > end)
        {
            LogBusy();
            throw Common::StateError(std::string("The loaded game does not come to rest (") + busy + ")");
        }
        std::this_thread::sleep_for(PollInterval);
    }
}

} // namespace SaveState
