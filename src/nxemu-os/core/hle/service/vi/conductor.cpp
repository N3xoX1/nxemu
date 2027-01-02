// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/vi/conductor.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frame_lead.h"
#include "core/perf_stats.h"
#include "core/hle/service/vi/container.h"
#include "core/hle/service/vi/display_list.h"
#include "core/hle/service/vi/vsync_manager.h"
#include "os_settings.h"
#include <nxemu-module-spec/system_loader.h>
#include <nxemu-video/video_settings_identifiers.h>
#include <chrono>

constexpr auto FrameNs = std::chrono::nanoseconds{1000000000 / 60};

extern IModuleSettings * g_settings;

namespace Service::VI
{

Conductor::Conductor(Core::System & system, Container & container, DisplayList & displays) :
    m_system(system), m_container(container)
{
    displays.ForEachDisplay([&](Display & display) {
        m_vsync_managers.insert({display.GetId(), VsyncManager{}});
    });

    // Keep speed limiting on the guest CPU in debug single-core mode.
    if (system.IsMulticore()) {
        m_event = Core::Timing::CreateEvent(
            "ScreenComposition",
            [this](int64_t time, std::chrono::nanoseconds late) -> std::optional<std::chrono::nanoseconds> {
                bool normal_speed{};
                const int64_t duration = this->ScheduleNextFrame(&normal_speed);
                if (normal_speed && osSettings.input_lag_mode.load(std::memory_order_relaxed) != static_cast<int32_t>(InputLagMode::Normal)) {
                    const std::chrono::nanoseconds now = std::chrono::steady_clock::now().time_since_epoch();
                    m_refresh_time = time;
                    m_refresh_host_time = (now - late).count();
                    m_refresh_duration = duration;
                } else {
                    m_refresh_duration = 0;
                }
                this->RequestVsync();
                return std::chrono::nanoseconds(duration);
            });
        m_early_event = Core::Timing::CreateEvent(
            "EarlyFrame",
            [this](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                this->RequestEarlyFrame();
                return std::nullopt;
            });
        m_early_event->precise.store(true, std::memory_order_relaxed);
        // A frame that comes after its time is shown as soon as the game queues it
        system.FrameLead().SetWake([this] { this->RequestEarlyFrame(); });
    } else {
        m_event = Core::Timing::CreateEvent(
            "ScreenComposition",
            [this](int64_t, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                this->RequestVsync();
                m_system.SpeedLimiter().DoSpeedLimiting(m_system.CoreTiming().GetGlobalTimeUs());
                return std::chrono::nanoseconds(this->ScheduleNextFrame());
            });
    }

    system.CoreTiming().ScheduleLoopingEvent(FrameNs, FrameNs, m_event);
    m_thread = std::jthread([this](std::stop_token token) { this->VsyncThread(token); });
}

Conductor::~Conductor()
{
    m_system.CoreTiming().UnscheduleEvent(m_event);

    m_thread.request_stop();
    m_signal.Set();
    m_thread.join();

    m_system.FrameLead().SetWake({});
    m_system.FrameLead().Reset();
    if (m_early_event) {
        m_system.CoreTiming().UnscheduleEvent(m_early_event);
    }
}

void Conductor::LinkVsyncEvent(uint64_t display_id, Event * event)
{
    std::scoped_lock lk{m_vsync_mutex};
    if (auto it = m_vsync_managers.find(display_id); it != m_vsync_managers.end())
    {
        it->second.LinkVsyncEvent(event);
    }
}

void Conductor::UnlinkVsyncEvent(uint64_t display_id, Event * event)
{
    std::scoped_lock lk{m_vsync_mutex};
    if (auto it = m_vsync_managers.find(display_id); it != m_vsync_managers.end())
    {
        it->second.UnlinkVsyncEvent(event);
    }
}

void Conductor::RequestVsync()
{
    m_refresh_due = true;
    m_requests.fetch_add(1, std::memory_order_acq_rel);
    m_signal.Set();
}

void Conductor::RequestEarlyFrame()
{
    m_early_due = true;
    m_requests.fetch_add(1, std::memory_order_acq_rel);
    m_signal.Set();
}

bool Conductor::IsIdle() const
{
    return m_finished_requests.load(std::memory_order_acquire) == m_requests.load(std::memory_order_acquire);
}

void Conductor::Serialize(Common::StateArchive & ar)
{
    ar(m_swap_interval, m_compose_speed_scale);
}

void Conductor::ProcessVsync()
{
    for (auto & [display_id, manager] : m_vsync_managers)
    {
        auto swap_interval = m_swap_interval.load(std::memory_order_relaxed);
        auto compose_speed_scale = m_compose_speed_scale.load(std::memory_order_relaxed);
        m_container.ComposeOnDisplay(&swap_interval, &compose_speed_scale, display_id);
        m_swap_interval.store(swap_interval, std::memory_order_relaxed);
        m_compose_speed_scale.store(compose_speed_scale, std::memory_order_relaxed);
        std::scoped_lock lk{m_vsync_mutex};
        manager.SignalVsync();
    }
}

void Conductor::ScheduleEarlyFrame()
{
    // An event of the refresh before that is still to come shows nothing any more
    m_early_depth = 0;
    Core::FrameLead & frame_lead = m_system.FrameLead();
    const int64_t duration = m_refresh_duration;
    if (duration == 0)
    {
        if (frame_lead.IsActive())
        {
            frame_lead.Reset();
        }
        return;
    }
    frame_lead.WaitForFrame(false);
    const bool paced_display = m_system.GetVideo().DisplayIsPaced();
    const bool minimal = osSettings.input_lag_mode.load(std::memory_order_relaxed) == static_cast<int32_t>(InputLagMode::Minimal);
    const int64_t reserve = minimal ? Core::FrameLead::LeastReserve(duration) : Core::FrameLead::ONE_PICTURE_NS;
    for (const auto & [display_id, manager] : m_vsync_managers)
    {
        const std::optional<Nvnflinger::ShownFrame> shown = m_container.GetShownFrame(display_id);
        if (!shown)
        {
            continue;
        }
        const std::optional<Core::FrameLead::EarlyFrame> early = frame_lead.OnRefresh(m_refresh_host_time, duration, shown->consumer_id, shown->frame_number, paced_display, reserve);
        if (early)
        {
            m_early_depth = early->depth;
            if (early->depth > 1)
            {
                // The frame before it, unless it was shown already: this is the first time that the
                // second one is taken, or a frame came late
                m_container.ShowEarlyOnDisplay(display_id, 1);
            }
            if (early->delay <= 0)
            {
                this->ShowEarlyFrame();
            }
            else
            {
                m_system.CoreTiming().RescheduleEvent(std::chrono::nanoseconds(m_refresh_time + early->delay), m_early_event, true);
            }
        }
        return;
    }
    frame_lead.Reset();
}

void Conductor::ShowEarlyFrame()
{
    if (m_early_depth == 0)
    {
        return;
    }
    Core::FrameLead & frame_lead = m_system.FrameLead();
    frame_lead.WaitForFrame(true);
    for (const auto & [display_id, manager] : m_vsync_managers)
    {
        if (m_container.ShowEarlyOnDisplay(display_id, m_early_depth))
        {
            frame_lead.WaitForFrame(false);
            m_early_depth = 0;
            return;
        }
    }
}

void Conductor::VsyncThread(std::stop_token token)
{
    Common::SetCurrentThreadName("VSyncThread");

    while (!token.stop_requested())
    {
        m_signal.Wait();

        if (token.stop_requested())
        {
            return;
        }

        if (m_system.IsShuttingDown())
        {
            return;
        }

        const uint64_t requested = m_requests.load(std::memory_order_acquire);
        // Once the refresh is there, it shows the frame itself
        const bool early_due = m_early_due.exchange(false);
        if (m_refresh_due.exchange(false))
        {
            this->ProcessVsync();
            if (m_early_event)
            {
                this->ScheduleEarlyFrame();
            }
        }
        else if (early_due)
        {
            this->ShowEarlyFrame();
        }
        m_finished_requests.store(requested, std::memory_order_release);
    }
}

int64_t Conductor::ScheduleNextFrame(bool * out_normal_speed)
{
    // Without a speed limit the game never waits for the screen: these events are too close to each
    // other to stay awake for each one
    constexpr int64_t MinPreciseFrameNs = 2'000'000;
    const int64_t ticks = GetNextTicks(out_normal_speed);
    m_event->precise.store(ticks >= MinPreciseFrameNs, std::memory_order_relaxed);
    return ticks;
}

int64_t Conductor::GetNextTicks(bool * out_normal_speed) const
{
    auto speed_scale = 1.f;
    if (osSettings.use_multi_core)
    {
        if (osSettings.use_speed_limit)
        {
            // Scales the speed based on speed_limit setting on MC. SC is handled by
            // SpeedLimiter::DoSpeedLimiting.
            speed_scale = 100.f / osSettings.speed_limit;
        }
        else
        {
            // Run at unlocked framerate.
            speed_scale = 0.01f;
        }
    }

    // Adjust by speed limit determined during composition.
    speed_scale /= m_compose_speed_scale.load(std::memory_order_relaxed);

    if (m_system.GetNVDECActive() && osSettings.use_video_framerate)
    {
        // Run at intended presentation rate during video playback.
        speed_scale = 1.f;
    }

    const float effective_fps =
        60.f / static_cast<float>(m_swap_interval.load(std::memory_order_relaxed));
    if (out_normal_speed)
    {
        *out_normal_speed = speed_scale == 1.f;
    }
    const double period = static_cast<double>(speed_scale) * (1000000000.0 / effective_fps);
    if (speed_scale != 1.f)
    {
        return static_cast<int64_t>(period);
    }
    // At normal speed, stay with a host display that is slightly slower
    return static_cast<int64_t>(period * (1.0 + m_system.GetVideo().DisplayStretchPpm() / 1e6));
}

} // namespace Service::VI
