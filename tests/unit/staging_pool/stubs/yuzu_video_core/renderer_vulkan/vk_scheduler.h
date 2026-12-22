// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>

#include <vulkan/vulkan_core.h>

#include "yuzu_common/common_types.h"

namespace Vulkan {

class MasterSemaphore {
public:
    u64 KnownGpuTick() const noexcept {
        return gpu_tick;
    }

    void Refresh() noexcept {
        ++refreshes;
        gpu_tick = std::max(gpu_tick, pending_gpu_tick);
    }

    u64 gpu_tick = 0;
    u64 pending_gpu_tick = 0;
    u64 refreshes = 0;
};

/// Submissions as in the real scheduler: the commands of tick N are submitted by the flush that
/// moves the current tick past N. The GPU completes nothing until the test or a wait says so.
class Scheduler {
public:
    u64 CurrentTick() const noexcept {
        return current_tick;
    }

    bool IsFree(u64 tick) const noexcept {
        return semaphore.gpu_tick >= tick;
    }

    u64 Flush(VkSemaphore = nullptr, VkSemaphore = nullptr) {
        ++submissions;
        return current_tick++;
    }

    void Finish(VkSemaphore = nullptr, VkSemaphore = nullptr) {
        Wait(Flush());
    }

    void Wait(u64 tick) {
        if (tick >= current_tick) {
            Flush();
        }
        ++waits;
        CompleteUpTo(tick);
    }

    void CompleteUpTo(u64 tick) {
        semaphore.gpu_tick = std::max(semaphore.gpu_tick, std::min(tick, current_tick - 1));
    }

    MasterSemaphore& GetMasterSemaphore() const noexcept {
        return semaphore;
    }

    u64 current_tick = 1;
    u64 submissions = 0;
    u64 waits = 0;
    mutable MasterSemaphore semaphore;
};

} // namespace Vulkan
