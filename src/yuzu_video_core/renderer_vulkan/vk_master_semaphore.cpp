// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include <thread>

#include "common/polyfill_ranges.h"
#include "module_common/log.h"
#include "video_settings.h"
#include "yuzu_video_core/frame_log.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/renderer_vulkan/vk_stall_profile.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
#include "yuzu_video_core/android/performance_hint.h"
#endif

namespace Vulkan {

constexpr uint64_t FENCE_RESERVE_SIZE = 8;

MasterSemaphore::MasterSemaphore(const Device& device_) : device(device_) {
    if (!device.HasTimelineSemaphore()) {
        static constexpr VkFenceCreateInfo fence_ci{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = nullptr, .flags = 0};
        free_queue.resize(FENCE_RESERVE_SIZE);
        std::ranges::generate(free_queue,
                              [&] { return device.GetLogical().CreateFence(fence_ci); });
        wait_thread = std::jthread([this](std::stop_token token) { WaitThread(token); });
        return;
    }

    static constexpr VkSemaphoreTypeCreateInfo semaphore_type_ci{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .pNext = nullptr,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    static constexpr VkSemaphoreCreateInfo semaphore_ci{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &semaphore_type_ci,
        .flags = 0,
    };
    semaphore = device.GetLogical().CreateSemaphore(semaphore_ci);

    if (!videoSettings.renderer_debug) {
        return;
    }
    // Validation layers have a bug where they fail to track resource usage when using timeline
    // semaphores and synchronizing with GetSemaphoreCounterValue. To workaround this issue, have
    // a separate thread waiting for each timeline semaphore value.
    debug_thread = std::jthread([this](std::stop_token stop_token) {
        uint64_t counter = 0;
        while (!stop_token.stop_requested()) {
            if (semaphore.Wait(counter, 10'000'000)) {
                ++counter;
            }
        }
    });
}

MasterSemaphore::~MasterSemaphore() = default;

void MasterSemaphore::Refresh() {
    if (!semaphore) {
        // If we don't support timeline semaphores, there's nothing to refresh
        return;
    }

    uint64_t this_tick{};
    uint64_t counter{};
    do {
        this_tick = gpu_tick.load(std::memory_order_acquire);
        try {
            counter = semaphore.GetCounter();
        } catch (const vk::Exception& exception) {
            if (exception.GetResult() != VK_ERROR_DEVICE_LOST) {
                throw;
            }
            MarkDeviceLost();
            return;
        }
        if (counter <= this_tick) {
            return;
        }
    } while (!gpu_tick.compare_exchange_weak(this_tick, counter, std::memory_order_release,
                                             std::memory_order_relaxed));
}

void MasterSemaphore::Wait(uint64_t tick) {
    // Includes fence-only devices. Avoid profiling, Android hint transitions
    // and the free queue lock when another waiter already observed completion.
    if (IsFree(tick)) {
        return;
    }
    const StallProfile profile{"gpu_wait", tick};
    if (!semaphore) {
        // If we don't support timeline semaphores, wait for the value normally
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        const Common::Android::PerformanceHintWait hint_wait;
#endif
        const VideoCommon::FrameLog::Part frame_part{VideoCommon::FrameTime::Gpu};
        std::unique_lock lk{free_mutex};
        free_cv.wait(lk, [&] { return gpu_tick.load(std::memory_order_relaxed) >= tick; });
        return;
    }

    // Update the GPU tick and try again
    Refresh();

    if (IsFree(tick)) {
        return;
    }

    // If none of the above is hit, fallback to a regular wait
    const VideoCommon::FrameLog::Part frame_part{VideoCommon::FrameTime::Gpu};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    const Common::Android::PerformanceHintWait hint_wait;
#endif
    try {
        while (!semaphore.Wait(tick)) {
        }
    } catch (const vk::Exception& exception) {
        if (exception.GetResult() != VK_ERROR_DEVICE_LOST) {
            throw;
        }
        MarkDeviceLost();
        return;
    }

    Refresh();
}

void MasterSemaphore::MarkDeviceLost() {
    device.ReportLoss();
    {
        std::scoped_lock lock{free_mutex};
        gpu_tick.store(std::numeric_limits<uint64_t>::max(), std::memory_order_release);
    }
    free_cv.notify_all();
}

VkResult MasterSemaphore::SubmitQueue(vk::CommandBuffer& cmdbuf, VkCommandBuffer upload_cmdbuf,
                                      VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                      uint64_t host_tick, TimelinePoint tile_binds) {
    if (semaphore) {
        return SubmitQueueTimeline(cmdbuf, upload_cmdbuf, signal_semaphore, wait_semaphore,
                                   host_tick, tile_binds);
    } else {
        // Tiles are only used with timeline semaphores
        return SubmitQueueFence(cmdbuf, upload_cmdbuf, signal_semaphore, wait_semaphore, host_tick);
    }
}

static constexpr std::array<VkPipelineStageFlags, 2> wait_stage_masks{
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
};

VkResult MasterSemaphore::SubmitOrSignal(const VkSubmitInfo& submit_info, VkFence fence,
                                         uint64_t host_tick) {
    const VkResult result = device.GetGraphicsQueue().Submit(submit_info, fence);
    if (result != VK_ERROR_OUT_OF_HOST_MEMORY && result != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        return result;
    }
    // The commands are lost, but the tick, the fence and the semaphores are still owed, and
    // only the queue may signal them: a host signal would pass work queued before them that
    // the GPU may still run. The same batch without its commands keeps the order.
    LOG_ERROR(Render_Vulkan, "vkQueueSubmit returned {} for tick {}, its commands are dropped",
              string_VkResult(result), host_tick);
    VkSubmitInfo empty_info = submit_info;
    empty_info.commandBufferCount = 0;
    empty_info.pCommandBuffers = nullptr;
    return device.GetGraphicsQueue().Submit(empty_info, fence);
}

VkResult MasterSemaphore::SubmitQueueTimeline(vk::CommandBuffer& cmdbuf,
                                              VkCommandBuffer upload_cmdbuf,
                                              VkSemaphore signal_semaphore,
                                              VkSemaphore wait_semaphore, uint64_t host_tick,
                                              TimelinePoint tile_binds) {
    const StallProfile profile{"driver_submit", host_tick};
    const VkSemaphore timeline_semaphore = *semaphore;

    const uint32_t num_signal_semaphores = signal_semaphore ? 2 : 1;
    const std::array signal_values{host_tick, uint64_t(0)};
    const std::array signal_semaphores{timeline_semaphore, signal_semaphore};

    // The upload command buffer runs first when there is one
    const std::array cmdbuffers{upload_cmdbuf, *cmdbuf};
    const bool has_upload = upload_cmdbuf != VK_NULL_HANDLE;

    static constexpr std::array<VkPipelineStageFlags, 2> wait_stages{
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    };
    std::array<VkSemaphore, 2> wait_semaphores{};
    std::array<uint64_t, 2> wait_values{};
    uint32_t num_wait_semaphores = 0;
    if (wait_semaphore) {
        wait_semaphores[num_wait_semaphores++] = wait_semaphore;
    }
    if (tile_binds.semaphore) {
        wait_semaphores[num_wait_semaphores] = tile_binds.semaphore;
        wait_values[num_wait_semaphores++] = tile_binds.value;
    }
    const VkTimelineSemaphoreSubmitInfo timeline_si{
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreValueCount = num_wait_semaphores,
        .pWaitSemaphoreValues = wait_values.data(),
        .signalSemaphoreValueCount = num_signal_semaphores,
        .pSignalSemaphoreValues = signal_values.data(),
    };
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &timeline_si,
        .waitSemaphoreCount = num_wait_semaphores,
        .pWaitSemaphores = wait_semaphores.data(),
        .pWaitDstStageMask = wait_stages.data(),
        .commandBufferCount = has_upload ? 2U : 1U,
        .pCommandBuffers = has_upload ? cmdbuffers.data() : &cmdbuffers[1],
        .signalSemaphoreCount = num_signal_semaphores,
        .pSignalSemaphores = signal_semaphores.data(),
    };

    return SubmitOrSignal(submit_info, VK_NULL_HANDLE, host_tick);
}

VkResult MasterSemaphore::SubmitQueueFence(vk::CommandBuffer& cmdbuf,
                                           VkCommandBuffer upload_cmdbuf,
                                           VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                           uint64_t host_tick) {
    const StallProfile profile{"driver_submit", host_tick};
    const uint32_t num_signal_semaphores = signal_semaphore ? 1 : 0;
    const uint32_t num_wait_semaphores = wait_semaphore ? 1 : 0;

    // The upload command buffer runs first when there is one
    const std::array cmdbuffers{upload_cmdbuf, *cmdbuf};
    const bool has_upload = upload_cmdbuf != VK_NULL_HANDLE;

    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = num_wait_semaphores,
        .pWaitSemaphores = &wait_semaphore,
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = has_upload ? 2U : 1U,
        .pCommandBuffers = has_upload ? cmdbuffers.data() : &cmdbuffers[1],
        .signalSemaphoreCount = num_signal_semaphores,
        .pSignalSemaphores = &signal_semaphore,
    };

    vk::Fence fence = GetFreeFence();
    VkResult result = SubmitOrSignal(submit_info, *fence, host_tick);

    if (result == VK_SUCCESS) {
        std::scoped_lock lock{wait_mutex};
        wait_queue.emplace(host_tick, std::move(fence));
        wait_cv.notify_one();
    }

    return result;
}

void MasterSemaphore::WaitThread(std::stop_token token) {
    while (!token.stop_requested()) {
        uint64_t host_tick;
        vk::Fence fence;
        {
            std::unique_lock lock{wait_mutex};
            Common::CondvarWait(wait_cv, lock, token, [this] { return !wait_queue.empty(); });
            if (token.stop_requested()) {
                return;
            }
            std::tie(host_tick, fence) = std::move(wait_queue.front());
            wait_queue.pop();
        }

        fence.Wait();
        fence.Reset();

        {
            std::scoped_lock lock{free_mutex};
            free_queue.push_front(std::move(fence));
            // Never undo the terminal tick published on device loss.
            if (gpu_tick.load(std::memory_order_relaxed) < host_tick) {
                gpu_tick.store(host_tick, std::memory_order_release);
            }
        }
        // Waiters wait for different ticks: waking only one can leave the one this tick frees asleep
        free_cv.notify_all();
    }
}

vk::Fence MasterSemaphore::GetFreeFence() {
    std::scoped_lock lock{free_mutex};
    if (free_queue.empty()) {
        static constexpr VkFenceCreateInfo fence_ci{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = nullptr, .flags = 0};
        return device.GetLogical().CreateFence(fence_ci);
    }

    vk::Fence fence = std::move(free_queue.back());
    free_queue.pop_back();
    return fence;
}

} // namespace Vulkan
