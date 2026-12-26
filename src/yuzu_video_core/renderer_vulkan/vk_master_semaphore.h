// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <queue>

#include <cstdint>
#include "common/polyfill_thread.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

class MasterSemaphore {
    using Waitable = std::pair<uint64_t, vk::Fence>;

public:
    explicit MasterSemaphore(const Device& device);
    ~MasterSemaphore();

    /// Returns the current logical tick.
    [[nodiscard]] uint64_t CurrentTick() const noexcept {
        return current_tick.load(std::memory_order_acquire);
    }

    /// Returns the last known GPU tick.
    [[nodiscard]] uint64_t KnownGpuTick() const noexcept {
        return gpu_tick.load(std::memory_order_acquire);
    }

    /// Lock-free atomic views for ResourceLifetimeManager (G1.1 / T10).
    [[nodiscard]] const std::atomic<uint64_t>* CurrentTickPtr() const noexcept {
        return &current_tick;
    }
    [[nodiscard]] const std::atomic<uint64_t>* KnownGpuTickPtr() const noexcept {
        return &gpu_tick;
    }

    /// Returns true when a tick has been hit by the GPU.
    [[nodiscard]] bool IsFree(uint64_t tick) const noexcept {
        return KnownGpuTick() >= tick;
    }

    /// Advance to the logical tick and return the old one
    [[nodiscard]] uint64_t NextTick() noexcept {
        return current_tick.fetch_add(1, std::memory_order_release);
    }

    /// Refresh the known GPU tick
    void Refresh();

    /// Waits for a tick to be hit on the GPU
    void Wait(uint64_t tick);

    /// Reports a device loss and considers all the work finished, since none of it will finish.
    void MarkDeviceLost();

    /// Submits the device graphics queue, updating the tick as necessary
    VkResult SubmitQueue(vk::CommandBuffer& cmdbuf, VkCommandBuffer upload_cmdbuf,
                         VkSemaphore signal_semaphore, VkSemaphore wait_semaphore, uint64_t host_tick);

private:
    VkResult SubmitQueueTimeline(vk::CommandBuffer& cmdbuf, VkCommandBuffer upload_cmdbuf,
                                 VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                 uint64_t host_tick);
    /// Submits a batch. When it runs out of memory, submits it again without its commands so
    /// its tick, fence and semaphores are still signaled in queue order.
    VkResult SubmitOrSignal(const VkSubmitInfo& submit_info, VkFence fence, uint64_t host_tick);

    VkResult SubmitQueueFence(vk::CommandBuffer& cmdbuf, VkCommandBuffer upload_cmdbuf,
                              VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                              uint64_t host_tick);

    void WaitThread(std::stop_token token);

    vk::Fence GetFreeFence();

private:
    const Device& device;             ///< Device.
    vk::Semaphore semaphore;          ///< Timeline semaphore.
    std::atomic<uint64_t> gpu_tick{0};     ///< Current known GPU tick.
    std::atomic<uint64_t> current_tick{1}; ///< Current logical tick.
    std::mutex wait_mutex;
    std::mutex free_mutex;
    std::condition_variable free_cv;
    std::condition_variable_any wait_cv;
    std::queue<Waitable> wait_queue;  ///< Queue for the fences to be waited on by the wait thread.
    std::deque<vk::Fence> free_queue; ///< Holds available fences for submission.
    std::jthread debug_thread;        ///< Debug thread to workaround validation layer bugs.
    std::jthread wait_thread;         ///< Helper thread that waits for submitted fences.
};

} // namespace Vulkan
