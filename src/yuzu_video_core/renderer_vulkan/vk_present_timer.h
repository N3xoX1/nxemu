// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

#include "common/polyfill_thread.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Swapchain;

/// Waits for the frames of the game to be shown, on its own thread, and tells display_pace when
/// each one was. Another thread waits for the GPU to be done with them: a frame is often ready
/// before the one ahead of it is shown, and has to be seen then.
class PresentWaitTimer {
public:
    explicit PresentWaitTimer(const Device& device, Swapchain& swapchain);
    ~PresentWaitTimer();

    /// Present thread: a frame was just given to the display. The thread starts with the first one.
    void Presented(uint64_t present_id);

    /// The work that draws a frame has to raise it to the id of its present. Null when the device
    /// has none: when the GPU is done stays unknown.
    [[nodiscard]] VkSemaphore ReadySemaphore() const {
        return *ready;
    }

private:
    struct Entry {
        uint64_t present_id;
        std::chrono::steady_clock::time_point given;
        std::chrono::steady_clock::time_point ready;
    };

    void WaitReady(std::stop_token stop);
    void WaitShown(std::stop_token stop);

    /// More frames than a display holds: it stopped showing them
    static constexpr std::size_t MAX_ENTRIES = 16;
    static constexpr uint64_t READY_TIMEOUT_NS = 200'000'000;
    /// A shown frame is ready: only its thread may still have to say so
    static constexpr std::chrono::milliseconds READY_DELAY{50};

    Swapchain& swapchain;
    vk::Semaphore ready;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::condition_variable_any ready_wake;
    std::deque<Entry> entries;
    /// The last frame that ready_thread is done with
    uint64_t last_ready{};
    std::jthread ready_thread;
    std::jthread thread;
};

} // namespace Vulkan
