// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>

#include "yuzu_video_core/gpu_time_status.h"
#include "yuzu_video_core/renderer_vulkan/vk_gpu_timer.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#ifdef NXEMU_VK_PASS_PROFILE
#include "yuzu_video_core/renderer_vulkan/vk_pass_profile.h"
#endif
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

GpuTimer::GpuTimer(const Device& device_, const MasterSemaphore& master_semaphore_)
    : device{device_}, master_semaphore{master_semaphore_} {}

GpuTimer::~GpuTimer() = default;

bool GpuTimer::Create() {
    if (pool) {
        return true;
    }
    if (unsupported) {
        return false;
    }
    unsupported = true;
    const std::vector<VkQueueFamilyProperties> families = device.GetPhysical().GetQueueFamilyProperties();
    const uint32_t bits = device.GetGraphicsFamily() < families.size()
                         ? families[device.GetGraphicsFamily()].timestampValidBits
                         : 0;
    period = device.GetTimestampPeriod();
    if (bits == 0 || period <= 0.0) {
        return false;
    }
    mask = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
    try {
        pool = device.GetLogical().CreateQueryPool({
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = PAIRS * 2,
            .pipelineStatistics = 0,
        });
    } catch (const vk::Exception&) {
        return false;
    }
    device.GetLogical().ResetQueryPool(*pool, 0, PAIRS * 2);
    unsupported = false;
    return true;
}

void GpuTimer::Collect() {
    while (head != tail && master_semaphore.IsFree(ticks[head % PAIRS])) {
        const uint32_t query = (head % PAIRS) * 2;
        std::array<uint64_t, 2> values{};
        if (device.GetLogical().GetQueryResults(*pool, query, 2, sizeof(values), values.data(),
                                                sizeof(uint64_t),
                                                VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const uint64_t start = values[0] & mask;
            const uint64_t end = values[1] & mask;
            if (start < last_end && last_end - start > mask / 2) {
                last_end = 0;
            }
            const uint64_t from = std::max(start, last_end);
            if (end > from) {
                VideoCore::gpu_time_status.Add(
                    static_cast<uint64_t>(static_cast<double>(end - from) * period));
            }
            if (end >= start) {
                last_end = std::max(last_end, end);
            }
        }
        device.GetLogical().ResetQueryPool(*pool, query, 2);
        head++;
    }
}

#ifdef NXEMU_VK_PASS_PROFILE
void GpuTimer::StartWorker() {
    const char* const path = std::getenv("NXEMU_VK_PASS_CSV");
    if (path && *path && Create()) {
        profile = std::make_unique<PassProfile>(device, master_semaphore, mask, period);
        if (profile->Open(path)) {
            profile->Activate();
        } else {
            profile.reset();
        }
    }
}

void GpuTimer::NextFrame() {
    PassProfile::NextFrame();
}

void GpuTimer::BeginProfile(vk::CommandBuffer cmdbuf, vk::CommandBuffer& main) {
    if (open && profile) {
        profile->Begin(cmdbuf, main);
    }
}
#endif

void GpuTimer::Begin(vk::CommandBuffer cmdbuf) {
    Collect();
    if (!VideoCore::gpu_time_status.Measuring() || tail - head == PAIRS || !Create()) {
        return;
    }
    cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, *pool, (tail % PAIRS) * 2);
    open = true;
}

void GpuTimer::End(vk::CommandBuffer cmdbuf, uint64_t tick) {
    if (!open) {
        return;
    }
    open = false;
#ifdef NXEMU_VK_PASS_PROFILE
    if (profile) {
        profile->End(cmdbuf, tick);
    }
#endif
    cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *pool, (tail % PAIRS) * 2 + 1);
    ticks[tail % PAIRS] = tick;
    tail++;
}

} // namespace Vulkan
