// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <vulkan/vulkan_core.h>

#include "yuzu_common/common_types.h"

namespace VideoCommon::IR {

using BlockId = std::uint64_t;

enum class BlockKind : std::uint8_t { Targets, Count };

struct DrawCommand {
    std::array<BlockId, static_cast<size_t>(BlockKind::Count)> blocks{};
};

struct DrawBlocks {
    DrawCommand command;
};

} // namespace VideoCommon::IR

namespace Vulkan {

/// A GPU that keeps up: every submission before the current one is complete.
class Scheduler {
public:
    u64 Flush() {
        ++submissions;
        has_recorded_work = false;
        return current_tick++;
    }

    bool HasRecordedWork() const {
        return has_recorded_work;
    }

    u64 CurrentTick() const {
        return current_tick;
    }

    bool IsFree(u64 tick) const {
        return tick < current_tick;
    }

    u64 RenderPassSplitCost() const {
        return 0;
    }

    void DispatchWork(bool) {}
    void DispatchWorkIfChunkFilled(size_t) {}

    u64 current_tick = 1;
    u64 submissions = 0;
    bool has_recorded_work = false;
};

class Device {
public:
    VkDriverId GetDriverID() const {
        return VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
    }
};

class StagingBufferPool {
public:
    StagingBufferPool(Scheduler& scheduler_, const bool& draw_locks_kept_)
        : scheduler{scheduler_}, draw_locks_kept{draw_locks_kept_} {}

    bool IsOverBudget() const {
        return over_budget;
    }

    void SubmitAndRelease() {
        waited_under_draw_locks = waited_under_draw_locks || draw_locks_kept;
        scheduler.Flush();
        over_budget = false;
    }

    Scheduler& scheduler;
    const bool& draw_locks_kept;
    bool over_budget = false;
    bool waited_under_draw_locks = false;
};

class RasterizerVulkan {
public:
    void FlushCommands();
    void FlushWork(const VideoCommon::IR::DrawBlocks* draw);

    void ReleaseDrawLocks() {
        draw_locks_kept = false;
    }

    void Draw(const VideoCommon::IR::DrawBlocks& draw) {
        FlushWork(&draw);
        draw_locks_kept = true;
        scheduler.has_recorded_work = true;
    }

    Scheduler scheduler;
    Device device;
    bool draw_locks_kept = false;
    StagingBufferPool staging_pool{scheduler, draw_locks_kept};
    VideoCommon::IR::BlockId previous_targets{};
    u32 draw_counter = 0;
};

#include "flush_work.inc"

} // namespace Vulkan

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

/// A guest command list that ends right after the draw that went over the staging budget.
void CommandListEndingAfterBudgetDrawIsSubmitted() {
    Vulkan::RasterizerVulkan rasterizer;
    const VideoCommon::IR::DrawBlocks draw{};
    rasterizer.Draw(draw);
    rasterizer.Draw(draw);
    rasterizer.staging_pool.over_budget = true;
    rasterizer.Draw(draw);
    Check(rasterizer.scheduler.submissions == 1, "the staging budget did not submit");
    rasterizer.FlushCommands();
    Check(rasterizer.scheduler.submissions == 2,
          "the draw after the budget submission was not submitted with its command list");
    Check(!rasterizer.scheduler.HasRecordedWork(), "recorded work was left unsubmitted");
}

void BudgetSubmissionReleasesDrawLocks() {
    Vulkan::RasterizerVulkan rasterizer;
    const VideoCommon::IR::DrawBlocks draw{};
    rasterizer.Draw(draw);
    rasterizer.staging_pool.over_budget = true;
    rasterizer.Draw(draw);
    Check(!rasterizer.staging_pool.waited_under_draw_locks,
          "the pool could wait for the GPU while the draw locks were kept");
}

} // Anonymous namespace

int main() {
    CommandListEndingAfterBudgetDrawIsSubmitted();
    BudgetSubmissionReleasesDrawLocks();
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::puts("FlushWork staging budget: all checks passed");
    return 0;
}
