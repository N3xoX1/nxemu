// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/polyfill_thread.h"

#include <cstdint>
#include <nxemu-module-spec/video.h>
#include <semaphore>

namespace Service::Nvidia::NvCore
{
template <typename Video>
bool WaitForSyncpointUnlessStopped(Video & video, uint32_t id, uint32_t threshold, std::stop_token stop)
{
    using Wake = std::counting_semaphore<2>;
    Wake wake{0};
    // Must only wake: a syncpoint action may request the stop while the video module holds its syncpoint lock.
    const std::stop_callback on_stop{stop, [&wake] { wake.release(); }};
    const HostActionCallback on_reached = [](uint32_t, void * user_data) { static_cast<Wake *>(user_data)->release(); };

    const uint32_t action = video.HostSyncpointRegisterAction(id, threshold, on_reached, 0, &wake);
    const bool already_reached = action == 0;
    if (already_reached)
    {
        return true;
    }
    wake.acquire();
    // Also waits for an action that is still running, so that it does not outlive wake.
    video.DeregisterHostAction(id, action);
    return !stop.stop_requested();
}
} // namespace Service::Nvidia::NvCore
