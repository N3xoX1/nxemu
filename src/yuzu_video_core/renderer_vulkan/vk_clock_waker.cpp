// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <vector>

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

/// Fills that start later than this waited for the work of the game
constexpr std::chrono::microseconds WAITED{500};

/// How often to check if the game keeps the card busy. The first fills tell it sooner.
constexpr std::chrono::milliseconds CHECK_TIME{100};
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
    CreateTimestamps();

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
    if (timestamps) {
        // Once all the work of the game sent before is done
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, *timestamps, 0);
    }
    for (uint32_t i = 0; i < FILLS; ++i) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               BARRIER);
        cmdbuf.FillBuffer(*buffer, 0, VK_WHOLE_SIZE, i);
    }
    if (timestamps) {
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *timestamps, 1);
    }
    cmdbuf.End();

    thread = std::jthread([this](std::stop_token stop_token) { Run(stop_token); });
}

ClockWaker::~ClockWaker() = default;

void ClockWaker::CreateTimestamps() {
    const std::vector<VkQueueFamilyProperties> families =
        device.GetPhysical().GetQueueFamilyProperties();
    const uint32_t bits = device.GetGraphicsFamily() < families.size()
                              ? families[device.GetGraphicsFamily()].timestampValidBits
                              : 0;
    timestamp_period = device.GetTimestampPeriod();
    if (bits == 0 || timestamp_period <= 0.0) {
        return;
    }
    timestamp_mask = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
    timestamps = device.GetLogical().CreateQueryPool({
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2,
        .pipelineStatistics = 0,
    });
    device.GetLogical().ResetQueryPool(*timestamps, 0, 2);
}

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
    Clock::duration check_time = TRIAL_TIME;
    while (true) {
        const Clock::time_point now = Clock::now();
        {
            std::unique_lock lock{mutex};
            if (now >= end) {
                Common::CondvarWait(condition, lock, stop_token, [this] { return is_requested; });
                start = Clock::now();
                busy = {};
                check_time = TRIAL_TIME;
            }
            if (stop_token.stop_requested()) {
                return;
            }
            if (is_requested) {
                is_requested = false;
                end = Clock::now() + WORK_TIME;
            }
        }
        const std::optional<std::chrono::nanoseconds> waited = Fill();
        if (!waited) {
            return;
        }
        if (*waited > WAITED) {
            busy += std::chrono::duration_cast<Clock::duration>(*waited);
        }
        const Clock::time_point done = Clock::now();
        if (done - start > check_time) {
            if (busy * 100 > (done - start) * MAX_BUSY_PERCENT) {
                end = done;
            }
            // Only the last moments count: the game can get busy long after the first fills
            start = done;
            busy = {};
            check_time = CHECK_TIME;
        }
    }
}

std::chrono::nanoseconds ClockWaker::FillTime() {
    if (!timestamps) {
        return {};
    }
    const vk::Device& logical = device.GetLogical();
    std::array<uint64_t, 2> values{};
    const VkResult result =
        logical.GetQueryResults(*timestamps, 0, 2, sizeof(values), values.data(),
                                sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    logical.ResetQueryPool(*timestamps, 0, 2);
    if (result != VK_SUCCESS) {
        return {};
    }
    const uint64_t ticks = (values[1] - values[0]) & timestamp_mask;
    return std::chrono::nanoseconds{
        static_cast<int64_t>(static_cast<double>(ticks) * timestamp_period)};
}

std::optional<std::chrono::nanoseconds> ClockWaker::Fill() {
    try {
        fence.Reset();
    } catch (const vk::Exception& exception) {
        LOG_WARNING(Render_Vulkan, "The GPU clocks are left alone: {}", exception.what());
        return std::nullopt;
    }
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
    std::chrono::steady_clock::time_point submitted;
    {
        std::scoped_lock lock{device.QueueMutex()};
        submitted = std::chrono::steady_clock::now();
        result = device.GetGraphicsQueue().Submit(submit_info, *fence);
    }
    if (result == VK_SUCCESS) {
        result = fence.Wait();
    }
    if (result != VK_SUCCESS) {
        LOG_WARNING(Render_Vulkan, "The GPU clocks are left alone: {}", string_VkResult(result));
        return std::nullopt;
    }
    const std::chrono::nanoseconds elapsed = std::chrono::steady_clock::now() - submitted;
    return std::max(elapsed - FillTime(), std::chrono::nanoseconds{0});
}

} // namespace Vulkan
