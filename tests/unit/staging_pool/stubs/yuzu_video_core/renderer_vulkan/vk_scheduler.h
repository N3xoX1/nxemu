// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>

#include <vulkan/vulkan_core.h>

#include <cstdint>

namespace Vulkan {

class MasterSemaphore {
public:
    uint64_t KnownGpuTick() const noexcept {
        return gpu_tick;
    }

    void Refresh() noexcept {
        ++refreshes;
        gpu_tick = std::max(gpu_tick, pending_gpu_tick);
    }

    uint64_t gpu_tick = 0;
    uint64_t pending_gpu_tick = 0;
    uint64_t refreshes = 0;
};

/// Submissions as in the real scheduler: the commands of tick N are submitted by the flush that
/// moves the current tick past N. The GPU completes nothing until the test or a wait says so.
class Scheduler {
public:
    uint64_t CurrentTick() const noexcept {
        return current_tick;
    }

    bool IsFree(uint64_t tick) const noexcept {
        return semaphore.gpu_tick >= tick;
    }

    uint64_t Flush(VkSemaphore = nullptr, VkSemaphore = nullptr) {
        ++submissions;
        return current_tick++;
    }

    void Finish(VkSemaphore = nullptr, VkSemaphore = nullptr) {
        Wait(Flush());
    }

    void Wait(uint64_t tick) {
        if (tick >= current_tick) {
            Flush();
        }
        ++waits;
        CompleteUpTo(tick);
    }

    void CompleteUpTo(uint64_t tick) {
        semaphore.gpu_tick = std::max(semaphore.gpu_tick, std::min(tick, current_tick - 1));
    }

    MasterSemaphore& GetMasterSemaphore() const noexcept {
        return semaphore;
    }

    uint64_t current_tick = 1;
    uint64_t submissions = 0;
    uint64_t waits = 0;
    mutable MasterSemaphore semaphore;
};

} // namespace Vulkan
