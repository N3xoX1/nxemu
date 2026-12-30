// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>

#include "common/literals.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "module_common/log.h"
#include "yuzu_video_core/renderer_vulkan/vk_clock_waker.h"
#include "yuzu_video_core/vulkan_common/vk_enum_string_helper.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {

using namespace Common::Literals;

namespace {
constexpr VkDeviceSize FILL_BYTES = 2_MiB;

/// One fill is so short that the time goes to the submission
constexpr uint32_t FILLS = 16;

/// The card lowers its clocks again soon after its last work, and the game can take a second to use
/// what it loaded
constexpr std::chrono::milliseconds WORK_TIME{1500};

/// A submission that takes longer than this waited for the work of the game
constexpr std::chrono::microseconds WAITED{500};

/// The first fills tell if the game keeps the card busy
constexpr std::chrono::milliseconds TRIAL_TIME{20};
constexpr int MAX_BUSY_PERCENT = 25;
} // Anonymous namespace

ClockWaker::ClockWaker(const Device& device_, const MemoryAllocator& allocator) : device{device_} {
    const vk::Device& logical = device.GetLogical();
    buffer = allocator.CreateBuffer(
        {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = FILL_BYTES,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        MemoryUsage::DeviceLocal);
    fence = logical.CreateFence({
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    command_pool = logical.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    command_buffers = command_pool.Allocate(1, VK_COMMAND_BUFFER_LEVEL_PRIMARY);

    const vk::CommandBuffer cmdbuf{command_buffers[0], device.GetDispatchLoader()};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = 0,
        .pInheritanceInfo = nullptr,
    });
    static constexpr VkMemoryBarrier BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    for (uint32_t i = 0; i < FILLS; ++i) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               BARRIER);
        cmdbuf.FillBuffer(*buffer, 0, VK_WHOLE_SIZE, i);
    }
    cmdbuf.End();

    thread = std::jthread([this](std::stop_token stop_token) { Run(stop_token); });
}

ClockWaker::~ClockWaker() = default;

void ClockWaker::Wake() {
    {
        std::scoped_lock lock{mutex};
        is_requested = true;
    }
    condition.notify_one();
}

void ClockWaker::Run(std::stop_token stop_token) {
    using Clock = std::chrono::steady_clock;

    Common::SetCurrentThreadName("VulkanClocks");
    Clock::time_point start{};
    Clock::time_point end{};
    Clock::duration busy{};
    while (true) {
        const Clock::time_point now = Clock::now();
        {
            std::unique_lock lock{mutex};
            if (now >= end) {
                Common::CondvarWait(condition, lock, stop_token, [this] { return is_requested; });
                start = Clock::now();
                busy = {};
            }
            if (stop_token.stop_requested()) {
                return;
            }
            if (is_requested) {
                is_requested = false;
                end = Clock::now() + WORK_TIME;
            }
        }
        const Clock::time_point submitted = Clock::now();
        if (!Fill()) {
            return;
        }
        const Clock::time_point done = Clock::now();
        if (done - submitted > WAITED) {
            busy += done - submitted;
        }
        if (done - start > TRIAL_TIME && busy * 100 > (done - start) * MAX_BUSY_PERCENT) {
            end = done;
        }
    }
}

bool ClockWaker::Fill() {
    fence.Reset();
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = command_buffers.data(),
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult result;
    {
        std::scoped_lock lock{device.QueueMutex()};
        result = device.GetGraphicsQueue().Submit(submit_info, *fence);
    }
    if (result == VK_SUCCESS) {
        result = fence.Wait();
    }
    if (result != VK_SUCCESS) {
        LOG_WARNING(Render_Vulkan, "The GPU clocks are left alone: {}", string_VkResult(result));
        return false;
    }
    return true;
}

} // namespace Vulkan
