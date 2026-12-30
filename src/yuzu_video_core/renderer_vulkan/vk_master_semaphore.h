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
#include "yuzu_video_core/gpu_ticks.h"
#include "yuzu_video_core/renderer_vulkan/vk_tile_memory.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

class MasterSemaphore : public VideoCommon::GpuTicks {
    using Waitable = std::pair<uint64_t, vk::Fence>;

public:
    explicit MasterSemaphore(const Device& device);
    ~MasterSemaphore();

    /// Refresh the known GPU tick
    void Refresh();

    /// Waits for a tick to be hit on the GPU
    void Wait(uint64_t tick);

    /// Reports a device loss and considers all the work finished, since none of it will finish.
    void MarkDeviceLost();

    /// Submits the device graphics queue, updating the tick as necessary
    VkResult SubmitQueue(vk::CommandBuffer& cmdbuf, VkCommandBuffer upload_cmdbuf,
                         VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                         uint64_t host_tick, TimelinePoint tile_binds = {});

    /// Signaled with each tick, or null when the ticks use fences
    [[nodiscard]] VkSemaphore TimelineSemaphore() const noexcept {
        return *semaphore;
    }

private:
    VkResult SubmitQueueTimeline(vk::CommandBuffer& cmdbuf, VkCommandBuffer upload_cmdbuf,
                                 VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                 uint64_t host_tick, TimelinePoint tile_binds);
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
