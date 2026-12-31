// An upload may run before the commands already recorded only when none of them uses its bytes.
// A copy that runs out of memory submits between marking its buffer and recording its command.
// The function bodies come directly from production, see extract.py.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <utility>
#include <vector>
#include <vulkan/vulkan_core.h>

#include "common/alignment.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"

using DAddr = std::uint64_t;

namespace Core {
constexpr std::uint64_t DEVICE_PAGESIZE = 4096;
}
namespace Common {
struct ScopedLockBoth {
    ScopedLockBoth(std::mutex& a, std::mutex& b) : lock{a, b} {}
    std::scoped_lock<std::mutex, std::mutex> lock;
};
} // namespace Common

namespace VideoCommon {
namespace IR {
struct ImageCopy { std::uint32_t length_x; };
struct BufferOperand { DAddr address; std::uint32_t pitch, height; };
struct ImageOperand {
    std::uint32_t bytes_per_pixel;
    struct { struct { std::uint32_t x; } origin; } params;
};
} // namespace IR
using IR::BufferCopy;
struct BufferImageCopy {
    std::uint32_t buffer_row_length, buffer_image_height;
    struct { std::int32_t base_level; } image_subresource;
    struct { std::int32_t x, y; } image_offset;
    struct { std::uint32_t width, height; } image_extent;
};
using ImageId = int;
constexpr ImageId NULL_IMAGE_ID = 0;
enum class ObtainBufferSynchronize { FullSynchronize };
enum class ObtainBufferOperation { DoNothing, MarkAsWritten };
} // namespace VideoCommon

struct { bool disable_buffer_reorder; } videoSettings{};

namespace vk {
struct CommandBuffer {
    void CopyBuffer(VkBuffer, VkBuffer, std::span<const VkBufferCopy>) const {}
};
} // namespace vk

namespace Vulkan {
struct Scheduler {
    std::uint64_t tick{1}, completed{0};
    /// Tick of the last recorded command
    std::uint64_t recorded{0};
    std::uint64_t CurrentTick() const { return tick; }
    bool IsFree(std::uint64_t value) const { return value <= completed; }
    void Finish() { completed = tick++; }
    void RequestOutsideRenderPassOperationContext() {}
    void MarkBufferWrite(VkBuffer) {}
    template <typename F> void Record(F&& f) { recorded = tick; f(vk::CommandBuffer{}); }
};

struct Buffer {
    explicit Buffer(Scheduler& scheduler_) : scheduler{scheduler_}, tracker{SIZE} {}
    static constexpr std::uint64_t SIZE = 1 << 20;
    Scheduler& scheduler;
    VideoCommon::UsageTracker tracker;
    std::uint64_t last_usage_tick{};
    VkBuffer Handle() const { return VK_NULL_HANDLE; }
    std::uint64_t SizeBytes() const { return SIZE; }
    std::uint64_t LastUsageTick() const { return last_usage_tick; }
    bool IsRegionUsed(std::uint64_t offset, std::uint64_t size) const {
        return tracker.IsUsed(offset, size);
    }
    void MarkUsage(std::uint64_t offset, std::uint64_t size) {
        tracker.Track(offset, size);
        TouchUsageTick();
    }
    void TouchUsageTick() { last_usage_tick = scheduler.CurrentTick(); }
};

struct BufferCacheRuntime {
    Scheduler& scheduler;
    std::uint64_t usage_tick_floor{};
    void NotifyRecorded(std::uint64_t start_tick) noexcept;
    std::uint64_t DirectDownloadTick(const Buffer& buffer) const noexcept;
    bool CanReorderUpload(const Buffer& buffer, std::span<const VideoCommon::BufferCopy> copies);
};

struct BufferCache {
    BufferCacheRuntime& runtime;
    Buffer& buffer;
    std::mutex mutex;
    bool CanObtainContinuousBuffer(DAddr, std::uint32_t, std::uint32_t) const { return true; }
    std::pair<Buffer*, std::uint32_t> ObtainBuffer(DAddr address, std::uint32_t,
                                                   VideoCommon::ObtainBufferSynchronize,
                                                   VideoCommon::ObtainBufferOperation) {
        return {&buffer, static_cast<std::uint32_t>(address)};
    }
    auto ObtainCPUBuffer(DAddr address, std::uint32_t size,
                         VideoCommon::ObtainBufferSynchronize sync,
                         VideoCommon::ObtainBufferOperation operation) {
        return ObtainBuffer(address, size, sync, operation);
    }
    template <typename F> void BufferOperations(F&& f) { f(); }
    bool DependenciesEnabled() const { return false; }
};

struct Image {
    Scheduler& scheduler;
    struct { int format; struct { std::uint32_t width, height; } size; } info{0, {64, 64}};
    void UploadMemory(VkBuffer, std::uint64_t, std::span<const VideoCommon::BufferImageCopy>) {
        scheduler.Record([](vk::CommandBuffer) {});
    }
};

struct TextureCache {
    Image image;
    bool out_of_memory{};
    std::mutex mutex;
    int DmaImageId(const VideoCommon::IR::ImageCopy&, const VideoCommon::IR::ImageOperand&, bool) { return 1; }
    int ImageFormat(int) const { return 0; }
    Image& GetImage(int) { return image; }
    void NotifyUnsafeWrite(DAddr, std::size_t, int, bool) {}
    std::pair<Image*, VideoCommon::BufferImageCopy> DmaBufferImageCopy(
        const VideoCommon::IR::ImageCopy&, const VideoCommon::IR::BufferOperand&,
        const VideoCommon::IR::ImageOperand&, int, bool) {
        return {&image, {}};
    }
    // StagingBufferPool::ReleaseMemory waits for the GPU when an allocation fails
    void Allocate() { if (out_of_memory) image.scheduler.Finish(); }
    void PrepareImage(int, bool, bool) { Allocate(); }
    void DownloadImageIntoBuffer(Image* target, VkBuffer, std::uint64_t,
                                 std::span<const VideoCommon::BufferImageCopy>) {
        Allocate();
        target->scheduler.Record([](vk::CommandBuffer) {});
    }
    template <typename... Args> void RecordImageTransferAccesses(Args&&...) {}
};

/// What the Vulkan class adds to the shared one
struct Host {
    struct CopyScope {
        explicit CopyScope(Scheduler&) {}
    };
    template <typename... Args> static bool AcceptsImageRows(Args&&...) { return true; }
    template <typename... Args> static bool AcceptsImageCopy(Args&&...) { return true; }
    static void MarkCopied(Buffer&) {}
};
} // namespace Vulkan

namespace VideoCore::Surface {
std::uint32_t BytesPerBlock(int) { return 4; }
} // namespace VideoCore::Surface

namespace VideoCommon {
template <class Derived, class BufferCache, class TextureCache, class Scheduler>
struct AccelerateDMACore {
    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    Scheduler& scheduler;
#include "image_copy.inc"
};
} // namespace VideoCommon

namespace Vulkan {
using AccelerateDMA =
    VideoCommon::AccelerateDMACore<Host, BufferCache, TextureCache, Scheduler>;

enum class MemoryUsage { Upload };
struct StagingBufferRef {
    VkBuffer buffer{};
    VkDeviceSize offset{};
    std::span<std::uint8_t> mapped_span;
};
struct StagingBufferPool {
    Scheduler& scheduler;
    bool out_of_memory{};
    std::vector<std::uint8_t> memory = std::vector<std::uint8_t>(4096);
    StagingBufferRef Request(std::size_t size, MemoryUsage) {
        if (out_of_memory) scheduler.Finish();
        return {VK_NULL_HANDLE, 0, std::span{memory}.first(size)};
    }
};
struct QueryValue {
    static constexpr bool GeneratesBaseBuffer = true;
    DAddr address;
    std::uint64_t value;
    std::size_t size;
};
struct StoredQueryValue {
    static constexpr bool GeneratesBaseBuffer = false;
    DAddr address;
    std::size_t size;
    std::size_t offset;
};
std::size_t FindOrExtendQueryPageGroup(std::vector<std::pair<DAddr, DAddr>>& groups, DAddr base,
                                       DAddr end, std::span<const std::size_t>) {
    groups.emplace_back(base, end);
    return groups.size() - 1;
}
void QueryCopyBarrier(vk::CommandBuffer, bool) {}
std::vector<VkBufferCopy> NonOverlappingQueryCopies(std::vector<VkBufferCopy> copies) {
    return copies;
}
struct QueryCacheRuntimeImpl {
    BufferCache& buffer_cache;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;
    std::vector<std::pair<DAddr, DAddr>> little_cache;
    std::vector<std::pair<VkBuffer, VkDeviceSize>> buffers_to_upload_to;
    std::vector<std::size_t> redirect_cache;
    std::vector<std::vector<VkBufferCopy>> copies_setup;
};
struct QueryCacheRuntime {
    QueryCacheRuntimeImpl* impl;
    template <typename SyncValuesType>
    void SyncValues(std::span<SyncValuesType> values, VkBuffer base_src_buffer = nullptr);
};

#include "upload_reorder.inc"
} // namespace Vulkan

namespace Metal {
using Vulkan::Scheduler;

struct Buffer {
    explicit Buffer(Scheduler& scheduler_) : scheduler{&scheduler_}, tracker{SIZE} {}
    static constexpr uint64_t SIZE = 1 << 20;
    Scheduler* scheduler;
    VideoCommon::UsageTracker tracker;
    uint64_t last_usage_tick{};
    uint64_t previous_usage_tick{};
    VkBuffer Handle() const { return VK_NULL_HANDLE; }
    uint64_t SizeBytes() const { return SIZE; }
    bool IsRegionUsed(uint64_t offset, uint64_t size) const noexcept;
    void MarkUsage(uint64_t offset, uint64_t size) noexcept;
    void TouchUsageTick() noexcept;
};

#include "metal_usage.inc"

struct BufferCache {
    Buffer& buffer;
    std::mutex mutex;
    bool CanObtainContinuousBuffer(DAddr, uint32_t, uint32_t) const { return true; }
    std::pair<Buffer*, uint32_t> ObtainBuffer(DAddr address, uint32_t,
                                              VideoCommon::ObtainBufferSynchronize,
                                              VideoCommon::ObtainBufferOperation) {
        return {&buffer, static_cast<uint32_t>(address)};
    }
    bool DependenciesEnabled() const { return false; }
};

struct Host : Vulkan::Host {
    static void MarkCopied(Buffer&) {}
};

using AccelerateDMA =
    VideoCommon::AccelerateDMACore<Host, BufferCache, Vulkan::TextureCache, Scheduler>;
} // namespace Metal

namespace {
int failures = 0;

void Check(bool condition, const char* kind, bool out_of_memory, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s, %s memory: %s\n", kind,
                     out_of_memory ? "out of" : "enough", what);
        ++failures;
    }
}

struct Fixture {
    Vulkan::Scheduler scheduler;
    Vulkan::Buffer buffer{scheduler};
    Vulkan::BufferCacheRuntime runtime{scheduler};
    Vulkan::BufferCache buffer_cache{runtime, buffer};
    Vulkan::TextureCache texture_cache{{scheduler}};
    Vulkan::StagingBufferPool staging_pool{scheduler};
    Vulkan::AccelerateDMA dma{buffer_cache, texture_cache, scheduler};
    Vulkan::QueryCacheRuntimeImpl query_impl{buffer_cache, scheduler, staging_pool};
    Vulkan::QueryCacheRuntime queries{&query_impl};

    bool CanReorder(std::uint64_t offset, std::uint64_t size) {
        const std::array copies{VideoCommon::BufferCopy{0, offset, size}};
        return runtime.CanReorderUpload(buffer, copies);
    }
};

constexpr DAddr ADDRESS = 0x2000;

template <typename F>
void Test(const char* kind, F&& copy) {
    for (const bool out_of_memory : {false, true}) {
        Fixture f;
        f.texture_cache.out_of_memory = f.staging_pool.out_of_memory = out_of_memory;
        Check(f.CanReorder(ADDRESS, 256), kind, out_of_memory, "unused bytes can go first");
        copy(f);
        Check(f.scheduler.recorded == f.scheduler.tick, kind, out_of_memory,
              "the copy is in the tick being recorded");
        Check((f.scheduler.tick != 1) == out_of_memory, kind, out_of_memory,
              "only a lack of memory submits");
        Check(!f.CanReorder(ADDRESS, 256), kind, out_of_memory,
              "an upload to the copied bytes must not pass the copy");
        Check(f.CanReorder(ADDRESS + 0x10000, 256), kind, out_of_memory,
              "an upload to other bytes can still go first");
        const std::uint64_t copied_tick = f.scheduler.tick;
        f.scheduler.Finish();
        Check(f.runtime.DirectDownloadTick(f.buffer) == copied_tick, kind, out_of_memory,
              "reading the buffer waits for the copy, and for nothing recorded after it");
        Check(f.CanReorder(ADDRESS, 256), kind, out_of_memory,
              "an upload can go first once the GPU has finished the copy");
    }
}
} // namespace

int main() {
    {
        // A draw marks its buffers, then runs out of memory twice before it is recorded
        Fixture f;
        Check(f.runtime.DirectDownloadTick(f.buffer) == 0, "draw", false,
              "a buffer that was never used has no tick to wait for");
        const std::uint64_t start_tick = f.scheduler.CurrentTick();
        f.buffer.MarkUsage(ADDRESS, 256);
        f.scheduler.Finish();
        f.scheduler.Finish();
        f.scheduler.Record([](vk::CommandBuffer) {});
        f.runtime.NotifyRecorded(start_tick);
        Check(f.runtime.DirectDownloadTick(f.buffer) == f.scheduler.recorded, "draw", true,
              "reading the buffer waits for the draw, not for its mark");
    }
    const VideoCommon::IR::ImageCopy image_copy{16};
    const VideoCommon::IR::BufferOperand buffer_operand{ADDRESS, 64, 4};
    const VideoCommon::IR::ImageOperand image_operand{4, {{0}}};
    Test("buffer to image", [&](Fixture& f) {
        f.dma.DmaBufferImageCopy<true>(image_copy, buffer_operand, image_operand);
    });
    Test("image to buffer", [&](Fixture& f) {
        f.dma.DmaBufferImageCopy<false>(image_copy, buffer_operand, image_operand);
    });
    Test("query values", [&](Fixture& f) {
        std::array values{Vulkan::QueryValue{ADDRESS, 1, 8}, Vulkan::QueryValue{ADDRESS + 8, 2, 8}};
        f.queries.SyncValues<Vulkan::QueryValue>(values);
    });
    {
        Fixture f;
        std::array values{Vulkan::StoredQueryValue{ADDRESS, 8, 0}};
        f.queries.SyncValues<Vulkan::StoredQueryValue>(values, VK_NULL_HANDLE);
        Check(!f.CanReorder(ADDRESS, 256), "stored query values", false,
              "an upload to the copied bytes must not pass the copy");
    }
    for (const bool out_of_memory : {false, true}) {
        Vulkan::Scheduler scheduler;
        Metal::Buffer buffer{scheduler};
        Metal::BufferCache buffer_cache{buffer};
        Vulkan::TextureCache texture_cache{{scheduler}, out_of_memory};
        Metal::AccelerateDMA dma{buffer_cache, texture_cache, scheduler};
        dma.DmaBufferImageCopy<true>(image_copy, buffer_operand, image_operand);
        const std::array copies{VideoCommon::BufferCopy{0, ADDRESS, 256}};
        Check(!VideoCommon::CanMoveUploadAhead(buffer, copies), "buffer to image on Metal",
              out_of_memory, "an upload to the copied bytes must not pass the copy");
    }
    if (failures == 0) {
        std::puts("upload_reorder: all checks passed");
    }
    return failures != 0;
}
