// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

#include "yuzu_video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// What a failed vkQueueSubmit or vkQueuePresentKHR of a swapchain image leaves behind
enum class PresentFailure {
    /// Out of memory. The submit or present may not have been queued, so the acquired image
    /// and its semaphores can still be held: only a new swapchain lets go of them.
    Recreate,
    /// Nothing can be shown anymore
    DeviceLost,
    /// Anything else: the caller raises it
    Raise,
};

constexpr PresentFailure ClassifyPresentFailure(VkResult result) {
    switch (result) {
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return PresentFailure::Recreate;
    case VK_ERROR_DEVICE_LOST:
        return PresentFailure::DeviceLost;
    default:
        return PresentFailure::Raise;
    }
}

/// Counts acquires that time out on the same swapchain. A presentation engine can keep its images
/// for good on some drivers, and every frame then waits for the whole timeout and is dropped.
/// Once acquires have only timed out for a while, the swapchain is made again. Short streaks
/// (backpressure from a busy compositor) never reach that. Each recovery that is not followed
/// by a successful acquire doubles the wait before the next one.
class AcquireTimeoutRecovery {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr unsigned MIN_TIMEOUTS = 3;
    static constexpr Clock::duration FIRST_WAIT = std::chrono::seconds{1};
    static constexpr Clock::duration MAX_WAIT = std::chrono::seconds{16};

    /// An acquire timed out on swapchain generation `generation`. Returns true when the
    /// swapchain should be made again.
    bool OnTimeout(Clock::time_point now, std::uint64_t generation) {
        if (generation != streak_generation) {
            // A new swapchain starts a new streak; the wait carries over until an image comes
            streak_generation = generation;
            timeouts = 0;
        }
        if (timeouts++ == 0) {
            streak_start = now;
        }
        if (timeouts < MIN_TIMEOUTS || now - streak_start < wait) {
            return false;
        }
        wait = std::min<Clock::duration>(wait * 2, MAX_WAIT);
        timeouts = 0;
        return true;
    }

    /// An image was acquired
    void OnAcquired() {
        timeouts = 0;
        wait = FIRST_WAIT;
    }

    [[nodiscard]] Clock::duration CurrentWait() const {
        return wait;
    }

private:
    std::uint64_t streak_generation{~std::uint64_t{0}};
    unsigned timeouts{};
    Clock::time_point streak_start{};
    Clock::duration wait{FIRST_WAIT};
};

} // namespace Vulkan
