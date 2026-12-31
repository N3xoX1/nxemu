// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/renderer_vulkan/vk_present_timer.h"

#include "common/thread.h"
#include "yuzu_video_core/display_pace.h"
#include "yuzu_video_core/renderer_vulkan/vk_swapchain.h"

namespace Vulkan {

PresentWaitTimer::~PresentWaitTimer() {
    if (thread.joinable()) {
        thread.request_stop();
        thread.join();
        // The next display may not be timed
        VideoCore::display_pace.Lost();
    }
}

void PresentWaitTimer::Presented(uint64_t present_id) {
    {
        std::scoped_lock lock{mutex};
        if (entries.size() >= MAX_ENTRIES) {
            entries.clear();
        }
        entries.push_back({present_id, std::chrono::steady_clock::now()});
    }
    wake.notify_one();
    if (!thread.joinable()) {
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }
}

void PresentWaitTimer::Run(std::stop_token stop) {
    Common::SetCurrentThreadName("PresentTimer");
    // A late wake up would count as a late frame
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    while (true) {
        Entry entry;
        {
            std::unique_lock lock{mutex};
            wake.wait(lock, stop, [this] { return !entries.empty(); });
            if (stop.stop_requested()) {
                return;
            }
            entry = entries.front();
            entries.pop_front();
        }
        if (swapchain.WaitForPresent(entry.present_id)) {
            VideoCore::display_pace.Shown(entry.given, std::chrono::steady_clock::now());
        } else {
            VideoCore::display_pace.Lost();
        }
    }
}

} // namespace Vulkan
