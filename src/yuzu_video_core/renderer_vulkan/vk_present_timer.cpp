// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_video_core/renderer_vulkan/vk_present_timer.h"

#include <algorithm>

#include "common/thread.h"
#include "yuzu_video_core/display_pace.h"
#include "yuzu_video_core/renderer_vulkan/vk_swapchain.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

PresentWaitTimer::PresentWaitTimer(const Device& device, Swapchain& swapchain_)
    : swapchain{swapchain_} {
    if (!device.CanWaitForPresents() || !device.HasTimelineSemaphore()) {
        return;
    }
    static constexpr VkSemaphoreTypeCreateInfo type{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .pNext = nullptr,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    ready = device.GetLogical().CreateSemaphore({
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &type,
        .flags = 0,
    });
}

PresentWaitTimer::~PresentWaitTimer() {
    if (thread.joinable()) {
        ready_thread.request_stop();
        thread.request_stop();
        if (ready_thread.joinable()) {
            ready_thread.join();
        }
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
        entries.push_back({present_id, std::chrono::steady_clock::now(), {}});
    }
    wake.notify_all();
    if (!thread.joinable()) {
        if (ready) {
            ready_thread = std::jthread([this](std::stop_token stop) { WaitReady(stop); });
        }
        thread = std::jthread([this](std::stop_token stop) { WaitShown(stop); });
    }
}

void PresentWaitTimer::WaitReady(std::stop_token stop) {
    Common::SetCurrentThreadName("PresentReady");
    // A late wake up would count as a late frame
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    while (true) {
        uint64_t present_id;
        {
            std::unique_lock lock{mutex};
            wake.wait(lock, stop, [this] {
                return !entries.empty() && entries.back().present_id > last_ready;
            });
            if (stop.stop_requested()) {
                return;
            }
            present_id = std::ranges::find_if(entries, [this](const Entry& entry) {
                             return entry.present_id > last_ready;
                         })->present_id;
        }
        std::chrono::steady_clock::time_point done{};
        try {
            if (ready.Wait(present_id, READY_TIMEOUT_NS)) {
                done = std::chrono::steady_clock::now();
            }
        } catch (const vk::Exception&) {
            // The threads that submit work report a lost device
        }
        {
            std::scoped_lock lock{mutex};
            last_ready = present_id;
            for (Entry& entry : entries) {
                if (entry.present_id == present_id) {
                    entry.ready = done;
                }
            }
        }
        ready_wake.notify_one();
    }
}

void PresentWaitTimer::WaitShown(std::stop_token stop) {
    Common::SetCurrentThreadName("PresentTimer");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    while (true) {
        uint64_t present_id;
        {
            std::unique_lock lock{mutex};
            wake.wait(lock, stop, [this] { return !entries.empty(); });
            if (stop.stop_requested()) {
                return;
            }
            present_id = entries.front().present_id;
        }
        const bool was_shown = swapchain.WaitForPresent(present_id);
        const std::chrono::steady_clock::time_point shown = std::chrono::steady_clock::now();
        Entry entry;
        {
            std::unique_lock lock{mutex};
            if (was_shown && ready) {
                ready_wake.wait_for(lock, READY_DELAY, [&] { return last_ready >= present_id; });
            }
            if (entries.empty() || entries.front().present_id != present_id) {
                // Presented dropped it
                continue;
            }
            entry = entries.front();
            entries.pop_front();
        }
        if (was_shown && ready && entry.ready == std::chrono::steady_clock::time_point{}) {
            // The GPU took too long to tell when it was ready. Without that it would be measured in
            // another way than the frames around it, so the next one goes on from the one before.
            continue;
        }
        if (was_shown) {
            VideoCore::display_pace.Shown(entry.given, shown, std::min(entry.ready, shown));
        } else {
            VideoCore::display_pace.Lost();
        }
    }
}

} // namespace Vulkan
