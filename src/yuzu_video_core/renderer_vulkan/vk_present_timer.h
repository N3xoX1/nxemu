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

namespace Vulkan {

class Swapchain;

/// Waits for the frames of the game to be shown, on its own thread, and tells display_pace when
/// each one was.
class PresentWaitTimer {
public:
    explicit PresentWaitTimer(Swapchain& swapchain_) : swapchain{swapchain_} {}
    ~PresentWaitTimer();

    /// Present thread: a frame was just given to the display. The thread starts with the first one.
    void Presented(uint64_t present_id);

private:
    struct Entry {
        uint64_t present_id;
        std::chrono::steady_clock::time_point given;
    };

    void Run(std::stop_token stop);

    /// More frames than a display holds: it stopped showing them
    static constexpr std::size_t MAX_ENTRIES = 16;

    Swapchain& swapchain;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::deque<Entry> entries;
    std::jthread thread;
};

} // namespace Vulkan
