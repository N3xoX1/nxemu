// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "common/literals.h"
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"

using namespace Common::Literals;
using Vulkan::MemoryUsage;
using Vulkan::Scheduler;
using Vulkan::StagingBufferPool;
using Vulkan::StagingBufferRef;

namespace {

constexpr size_t MAX_HELD_WHILE_LOADING = 512_MiB;

struct LiveBuffer {
    uint64_t size;
    MemoryUsage usage;
    std::unique_ptr<uint8_t[]> memory;
};

struct World {
    const Scheduler* scheduler = nullptr;
    std::map<VkBuffer, LiveBuffer> live;
    std::map<VkBuffer, uint64_t> last_use_tick;
    std::set<VkBuffer> waiting_for_record;
    uintptr_t next_handle = 1;
    size_t staging_bytes = 0;
    size_t peak_staging_bytes = 0;
    size_t destroyed = 0;
    int failures = 0;
};

World world;

void Fail(const char* what, VkBuffer buffer) {
    std::fprintf(stderr, "FAIL: %s (buffer %ju)\n", what,
                 static_cast<uintmax_t>(reinterpret_cast<uintptr_t>(buffer)));
    ++world.failures;
}

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++world.failures;
    }
}

bool IsInUse(VkBuffer buffer) {
    if (world.waiting_for_record.contains(buffer)) {
        return true;
    }
    const std::map<VkBuffer, uint64_t>::const_iterator use = world.last_use_tick.find(buffer);
    return use != world.last_use_tick.end() && !world.scheduler->IsFree(use->second);
}

void ResetWorld(const Scheduler& scheduler) {
    world.scheduler = &scheduler;
    world.last_use_tick.clear();
    world.waiting_for_record.clear();
    world.peak_staging_bytes = world.staging_bytes;
    world.destroyed = 0;
}

StagingBufferRef Take(StagingBufferPool& pool, size_t size, MemoryUsage usage,
                      bool deferred = false) {
    const StagingBufferRef ref = pool.Request(size, usage, deferred);
    if (ref.buffer != pool.StreamBuf()) {
        if (IsInUse(ref.buffer)) {
            Fail("handed out a buffer a command still uses", ref.buffer);
        }
        world.waiting_for_record.insert(ref.buffer);
    }
    return ref;
}

void Drain(Scheduler& scheduler) {
    scheduler.Finish();
}

void Record(const Scheduler& scheduler, const StagingBufferRef& ref) {
    world.waiting_for_record.erase(ref.buffer);
    world.last_use_tick[ref.buffer] = scheduler.CurrentTick();
}

/// Every command of earlier draws is recorded when a draw starts.
void StartDraw(StagingBufferPool& pool) {
    if (pool.IsOverBudget()) {
        pool.SubmitAndRelease();
    }
}

/// Sizes that land on different power of two levels, so few buffers can be reused.
size_t LoadingUploadSize(size_t draw) {
    static constexpr size_t SIZES[] = {12_MiB, 20_MiB, 40_MiB, 60_MiB, 24_MiB, 48_MiB};
    return SIZES[draw % std::size(SIZES)];
}

constexpr size_t LOADING_DRAWS = 30;

enum class GpuPace { Behind, KeepsUp };

/// Pass boundaries, periodic flushes and guest command lists submit too.
enum class OtherFlushes { None, AfterEveryDraw };

/// No frame passes while a scene loads.
void LoadScene(StagingBufferPool& pool, Scheduler& scheduler, GpuPace pace,
               OtherFlushes other_flushes = OtherFlushes::None) {
    for (size_t draw = 0; draw < LOADING_DRAWS; ++draw) {
        if (pace == GpuPace::KeepsUp) {
            scheduler.CompleteUpTo(scheduler.CurrentTick() - 1);
        }
        StartDraw(pool);
        Record(scheduler, Take(pool, LoadingUploadSize(draw), MemoryUsage::Upload));
        if (other_flushes == OtherFlushes::AfterEveryDraw) {
            scheduler.Flush();
        }
    }
}

void IntegratedLoadStaysBounded() {
    Vulkan::Device device;
    device.is_integrated = true;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        LoadScene(pool, scheduler, GpuPace::Behind);
        std::printf("integrated, GPU behind: peak %zu MiB, %ju submissions, %ju waits\n",
                    world.peak_staging_bytes / 1_MiB,
                    static_cast<uintmax_t>(scheduler.submissions),
                    static_cast<uintmax_t>(scheduler.waits));
        Check(world.peak_staging_bytes <= MAX_HELD_WHILE_LOADING,
              "integrated GPU: staging memory grew without bound during one load");
        Drain(scheduler);
    }
}

void IntegratedLoadDoesNotWaitForAGpuThatKeepsUp() {
    Vulkan::Device device;
    device.is_integrated = true;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        LoadScene(pool, scheduler, GpuPace::KeepsUp);
        std::printf("integrated, GPU keeps up: peak %zu MiB, %ju submissions, %ju waits\n",
                    world.peak_staging_bytes / 1_MiB,
                    static_cast<uintmax_t>(scheduler.submissions),
                    static_cast<uintmax_t>(scheduler.waits));
        Check(world.peak_staging_bytes <= MAX_HELD_WHILE_LOADING,
              "integrated GPU: staging memory grew while the GPU kept up");
        Check(scheduler.waits == 0, "integrated GPU: waited for a GPU that had completed its work");
        Drain(scheduler);
    }
}

void IntegratedLoadWithOtherFlushesStaysBounded() {
    Vulkan::Device device;
    device.is_integrated = true;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        LoadScene(pool, scheduler, GpuPace::Behind, OtherFlushes::AfterEveryDraw);
        std::printf("integrated, GPU behind, a flush after every draw: peak %zu MiB, %ju waits\n",
                    world.peak_staging_bytes / 1_MiB, static_cast<uintmax_t>(scheduler.waits));
        Check(world.peak_staging_bytes <= MAX_HELD_WHILE_LOADING,
              "integrated GPU: staging memory grew without bound over many submissions");
        Drain(scheduler);
    }
}

void DiscreteLoadIsUnchanged() {
    Vulkan::Device device;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        LoadScene(pool, scheduler, GpuPace::Behind);
        std::printf("discrete: peak %zu MiB, %ju submissions, %ju waits\n",
                    world.peak_staging_bytes / 1_MiB,
                    static_cast<uintmax_t>(scheduler.submissions),
                    static_cast<uintmax_t>(scheduler.waits));
        Check(scheduler.submissions == 0 && scheduler.waits == 0,
              "discrete GPU: the pool submitted or waited");
        Check(world.destroyed == 0, "discrete GPU: the pool freed a buffer during the load");
        Drain(scheduler);
    }
}

void IntegratedLoadKeepsDeferredBuffers() {
    Vulkan::Device device;
    device.is_integrated = true;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        std::vector<StagingBufferRef> readbacks;
        for (size_t readback = 0; readback < 3; ++readback) {
            readbacks.push_back(Take(pool, 96_MiB, MemoryUsage::Download, true));
            Record(scheduler, readbacks.back());
        }
        const size_t readback_bytes = world.staging_bytes;
        LoadScene(pool, scheduler, GpuPace::Behind);
        std::printf("integrated, %zu MiB of readbacks held: peak %zu MiB, %ju submissions\n",
                    readback_bytes / 1_MiB, world.peak_staging_bytes / 1_MiB,
                    static_cast<uintmax_t>(scheduler.submissions));
        Check(world.peak_staging_bytes <= readback_bytes + MAX_HELD_WHILE_LOADING,
              "integrated GPU: staging memory grew without bound next to readbacks");
        Check(scheduler.submissions < LOADING_DRAWS / 2,
              "integrated GPU: readbacks it cannot free made the pool submit at most draws");
        for (const StagingBufferRef& readback : readbacks) {
            Check(world.live.contains(readback.buffer),
                  "integrated GPU: freed a deferred buffer before FreeDeferred");
            pool.FreeDeferred(readback);
        }
        Drain(scheduler);
    }
}

void ReleaseMemoryKeepsUnrecordedInput() {
    Vulkan::Device device;
    device.is_integrated = true;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        for (size_t draw = 0; draw < 4; ++draw) {
            Record(scheduler, Take(pool, 60_MiB, MemoryUsage::Upload));
        }
        const StagingBufferRef input = Take(pool, 60_MiB, MemoryUsage::Upload);
        const size_t before = world.staging_bytes;
        pool.ReleaseMemory();
        std::printf("ReleaseMemory in one submission: %zu of %zu MiB freed\n",
                    (before - world.staging_bytes) / 1_MiB, before / 1_MiB);
        Check(world.live.contains(input.buffer), "ReleaseMemory freed an unrecorded input");
        Record(scheduler, input);
        Drain(scheduler);
    }
}

void WaitMidDrawKeepsTheInputs() {
    Vulkan::Device device;
    device.is_integrated = true;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        const StagingBufferRef old = Take(pool, 60_MiB, MemoryUsage::Upload);
        Record(scheduler, old);
        scheduler.Flush();
        const StagingBufferRef input = Take(pool, 60_MiB, MemoryUsage::Upload);
        const size_t before = world.staging_bytes;
        pool.FinishMidDraw();
        Check(scheduler.IsFree(world.last_use_tick[old.buffer]), "FinishMidDraw did not wait");
        Check(world.staging_bytes == before, "FinishMidDraw is not out of memory");
        // Same size: the pool must hand out the idle one, not the draw's input
        const StagingBufferRef next = Take(pool, 60_MiB, MemoryUsage::Upload);
        Check(next.buffer == old.buffer, "an idle buffer is reused after the wait");
        Record(scheduler, next);
        Record(scheduler, input);
        Drain(scheduler);
    }
}

void MissPathRefreshReusesCompletedStagingBuffer() {
    Vulkan::Device device;
    Vulkan::MemoryAllocator allocator;
    Scheduler scheduler;
    ResetWorld(scheduler);
    {
        StagingBufferPool pool(device, allocator, scheduler);
        const StagingBufferRef first = Take(pool, 60_MiB, MemoryUsage::Upload);
        Record(scheduler, first);
        const uint64_t submitted = scheduler.Flush();
        // GPU finished `submitted`, but KnownGpuTick() is still stale until Refresh() runs.
        scheduler.semaphore.pending_gpu_tick = submitted;
        const size_t bytes_before = world.staging_bytes;
        const uint64_t refreshes_before = scheduler.semaphore.refreshes;

        const StagingBufferRef second = Take(pool, 60_MiB, MemoryUsage::Upload);
        Check(second.buffer == first.buffer,
              "miss-path refresh did not reuse completed staging buffer");
        Check(world.staging_bytes == bytes_before,
              "miss-path refresh allocated extra staging memory");
        Check(scheduler.semaphore.refreshes > refreshes_before,
              "miss-path did not call MasterSemaphore::Refresh()");
        Record(scheduler, second);
        Drain(scheduler);
    }
}

} // Anonymous namespace

namespace Vulkan {

vk::Buffer MemoryAllocator::CreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage) {
    const VkBuffer handle = reinterpret_cast<VkBuffer>(world.next_handle++);
    LiveBuffer& buffer = world.live[handle];
    buffer.size = ci.size;
    buffer.usage = usage;
    std::span<uint8_t> mapped;
    if (usage == MemoryUsage::Stream) {
        buffer.memory.reset(new uint8_t[ci.size]);
        mapped = std::span<uint8_t>(buffer.memory.get(), ci.size);
    } else {
        world.staging_bytes += ci.size;
        world.peak_staging_bytes = std::max(world.peak_staging_bytes, world.staging_bytes);
    }
    return vk::Buffer(handle, mapped);
}

void vk::OnBufferDestroyed(VkBuffer handle) {
    const std::map<VkBuffer, LiveBuffer>::iterator buffer = world.live.find(handle);
    if (buffer == world.live.end()) {
        Fail("destroyed a buffer twice", handle);
        return;
    }
    if (IsInUse(handle)) {
        Fail("freed a buffer a command still uses", handle);
    }
    if (buffer->second.usage != MemoryUsage::Stream) {
        world.staging_bytes -= buffer->second.size;
        ++world.destroyed;
    }
    world.live.erase(buffer);
}

} // namespace Vulkan

int main() {
    IntegratedLoadStaysBounded();
    IntegratedLoadDoesNotWaitForAGpuThatKeepsUp();
    IntegratedLoadWithOtherFlushesStaysBounded();
    IntegratedLoadKeepsDeferredBuffers();
    DiscreteLoadIsUnchanged();
    ReleaseMemoryKeepsUnrecordedInput();
    WaitMidDrawKeepsTheInputs();
    MissPathRefreshReusesCompletedStagingBuffer();
    if (world.failures != 0) {
        std::fprintf(stderr, "%d failures\n", world.failures);
        return 1;
    }
    std::puts("staging pool: all checks passed");
    return 0;
}
