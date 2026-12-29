// SPDX-License-Identifier: GPL-2.0-or-later
// Which guest barriers let the open render pass go on, and what the end of the pass then waits for.
#include <cstdint>
#include <cstdio>
#include <utility>

#include <vulkan/vulkan_core.h>

namespace vk {
struct CommandBuffer {
    template <class... Args>
    void PipelineBarrier(Args&&...) {}
};
} // namespace vk

namespace Vulkan {

constexpr VkPipelineStageFlags IDLE_STAGES = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

struct PendingCompute {
    bool WasExecutionIdle() const {
        return false;
    }
    bool HasImageWrites() const {
        return false;
    }
};

struct Scheduler {
    bool IsInsideRenderPass() const {
        return inside;
    }
    bool RequestOutsideRenderPassOperationContext(VkPipelineStageFlags stages = 0,
                                                  const VkMemoryBarrier* barrier = nullptr) {
        pending_compute = false;
        if (!std::exchange(inside, false)) {
            return false;
        }
        ++passes_ended;
        end_stages = stages | std::exchange(wait_stages, 0);
        published = barrier != nullptr;
        return true;
    }
    void WaitAtPassEnd(VkPipelineStageFlags stages) {
        wait_stages |= stages;
    }
    bool HasPendingComputeBarrier() const {
        return pending_compute;
    }
    PendingCompute PendingCompute() const {
        return {};
    }
    void FlushPendingComputeBarrier() {
        pending_compute = false;
    }
    void ClearPendingComputeBarrier() {
        pending_compute = false;
    }
    void MarkExecutionIdle() {
        idle = true;
    }
    bool IsExecutionIdle() const {
        return idle;
    }
    template <class T>
    void Record(T&&) {}
    uint64_t CurrentTick() const {
        return 1;
    }

    bool inside{};
    bool idle{};
    bool pending_compute{};
    bool published{};
    uint32_t passes_ended{};
    VkPipelineStageFlags wait_stages{};
    VkPipelineStageFlags end_stages{};
};

struct TextureCache {
    bool DeferReadBarrier() {
        deferred = knows_writes;
        return knows_writes;
    }
    bool knows_writes{true};
    bool deferred{};
};

struct CoherenceManager {
    struct Tracker {
        void RecordBarrier(uint64_t) {}
    };
    bool DependenciesEnabled() const {
        return false;
    }
    Tracker Dependencies() {
        return {};
    }
};

struct Device {
    VkDriverId GetDriverID() const {
        return driver;
    }
    VkDriverId driver{VK_DRIVER_ID_MOLTENVK};
};

struct QueryCache {
    void NotifyWFI() {}
};

struct FenceManager {
    void SignalOrdering() {}
};

struct RasterizerVulkan {
    void WaitForIdle();
    void FragmentBarrier();
    void TiledCacheBarrier();
    bool KeepPassAtBarrier();
    void IdleBarrier(bool) {
        has_storage_writes = false;
    }
    VkPipelineStageFlags IdleBarrierStages() const {
        return IDLE_STAGES;
    }

    Scheduler scheduler;
    TextureCache texture_cache;
    CoherenceManager coherence_manager;
    Device device;
    QueryCache query_cache;
    FenceManager fence_manager;
    bool has_storage_writes{};
    VkPipelineStageFlags image_write_stages{};
};

#include "guest_barriers.inc"

} // namespace Vulkan

namespace {

using Vulkan::RasterizerVulkan;
using Barrier = void (RasterizerVulkan::*)();
int failures = 0;

void Check(bool condition, const char* barrier, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s: %s\n", barrier, what);
        ++failures;
    }
}

void CheckBarrier(const char* name, Barrier barrier) {
    {
        RasterizerVulkan r;
        r.scheduler.inside = true;
        (r.*barrier)();
        Check(r.scheduler.inside && r.texture_cache.deferred, name, "attachment writes keep the pass");
        Check(!r.scheduler.idle, name, "nothing is idle yet");
        r.scheduler.RequestOutsideRenderPassOperationContext();
        Check((r.scheduler.end_stages & Vulkan::IDLE_STAGES) != 0, name,
              "the end of the pass waits for the shaders that read before the barrier");
        r.scheduler.inside = true;
        r.scheduler.RequestOutsideRenderPassOperationContext();
        Check(r.scheduler.end_stages == 0, name, "the pass after it does not");
    }
    {
        RasterizerVulkan r;
        r.scheduler.inside = true;
        r.texture_cache.knows_writes = false;
        (r.*barrier)();
        Check(!r.scheduler.inside, name, "unknown attachment writes end the pass");
    }
    {
        RasterizerVulkan r;
        r.scheduler.inside = true;
        r.image_write_stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        (r.*barrier)();
        Check(!r.scheduler.inside, name, "image writes end the pass");
    }
    // Storage buffers and transform feedback
    if (barrier != &RasterizerVulkan::TiledCacheBarrier) {
        RasterizerVulkan r;
        r.scheduler.inside = true;
        r.has_storage_writes = true;
        (r.*barrier)();
        Check(!r.scheduler.inside && r.scheduler.published && !r.has_storage_writes, name,
              "storage writes end the pass and are published");
    }
    {
        RasterizerVulkan r;
        (r.*barrier)();
        Check(!r.texture_cache.deferred && r.scheduler.wait_stages == 0, name,
              "nothing is left for later outside of a pass");
    }
}

} // Anonymous namespace

int main() {
    CheckBarrier("WaitForIdle", &RasterizerVulkan::WaitForIdle);
    CheckBarrier("FragmentBarrier", &RasterizerVulkan::FragmentBarrier);
    CheckBarrier("TiledCacheBarrier", &RasterizerVulkan::TiledCacheBarrier);
    {
        RasterizerVulkan r;
        r.scheduler.pending_compute = true;
        r.WaitForIdle();
        Check(!r.scheduler.pending_compute && r.scheduler.idle, "WaitForIdle", "pending compute is waited for");
    }
    if (failures != 0) {
        return 1;
    }
    std::puts("Guest barriers and open passes: all checks passed");
    return 0;
}
