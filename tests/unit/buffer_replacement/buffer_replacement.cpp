// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Failures while BufferCache replaces buffers, and the order of its uploads.

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/literals.h"
#include "common/scope_exit.h"
#include "yuzu_common/common_types.h"
#include "yuzu_video_core/buffer_cache/overlap_placement.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"
#include "yuzu_video_core/coherence/guest_readbacks.h"
#include "yuzu_video_core/slot_vector.h"

namespace Core {
constexpr u64 DEVICE_PAGESIZE = 4096;
}
namespace Tegra {
struct MaxwellDeviceMemoryManager {
    static constexpr u32 AS_BITS = 34;
};
} // namespace Tegra

namespace VideoCommon {
using namespace Common::Literals;
using BufferId = Common::SlotId;

struct BufferCopy {
    u64 src_offset;
    u64 dst_offset;
    u64 size;
};
using Interval = std::pair<DAddr, u64>;

namespace Coherence {
struct Manager {
    enum class RangeEvent { GuestDownload };
    template <typename Memory>
    void OnDeviceRange(Memory&, RangeEvent, DAddr, u64) {}
    void SyncBufferGpuModifiedDevicePages(DAddr, u64) {}
    void SubtractBufferGpuModifiedRangeDeferred(DAddr addr, u64 size) {
        std::erase(gpu_ranges, Interval{addr, size});
    }
    GuestReadbacks& Readbacks() noexcept { return readbacks; }
    std::vector<Interval> gpu_ranges;
    GuestReadbacks readbacks;
};
} // namespace Coherence

struct Runtime;
struct Buffer {
    Buffer(Runtime& runtime, DAddr addr_, u64 size_);
    DAddr CpuAddr() const noexcept { return addr; }
    u64 SizeBytes() const noexcept { return size; }
    bool IsPicked() const noexcept { return picked; }
    void Pick() noexcept { picked = true; }
    void Unpick() noexcept { picked = false; }
    int StreamScore() const noexcept { return score; }
    void IncreaseStreamScore(int value) noexcept { score += value; }
    void MarkUsage(u64 offset, u64 bytes) noexcept { tracker.Track(offset, bytes); }

    DAddr addr;
    u64 size;
    bool picked{};
    int score{};
    UsageTracker tracker;
};

struct Staging {
    int buffer{};
    u64 offset{};
    std::span<u8> mapped_span;
};

struct Runtime {
    bool CanReorderUpload(const Buffer& buffer, std::span<const BufferCopy> copies) const {
        return !disable_reorder && std::ranges::none_of(copies, [&](const BufferCopy& copy) {
            return buffer.tracker.IsUsed(copy.dst_offset, copy.size);
        });
    }
    void CopyBuffer(Buffer&, int, std::span<const BufferCopy>, bool, bool reorder) {
        ++(reorder ? reordered : ordered);
    }
    void CopyBuffer(Buffer&, Buffer&, std::span<const BufferCopy>, bool) { ++joins; }
    void CopyBuffer(int, Buffer&, std::span<const BufferCopy>, bool) {}
    void ClearBuffer(Buffer&, u32, u64 size, u32) {
        ++clears;
        cleared_bytes += size;
    }
    bool ClearNewBuffer(Buffer&, u32, u64 size) {
        if (disable_reorder) {
            return false;
        }
        ++clears;
        cleared_bytes += size;
        return true;
    }
    Staging DownloadStagingBuffer(u64 size, bool = false) {
        if (fail_download) {
            throw std::runtime_error("no staging memory");
        }
        memory.assign(size, 0);
        return {.mapped_span = memory};
    }
    void FreeDeferredStagingBuffer(Staging&) {}
    void Finish() {
        if (on_finish) {
            std::exchange(on_finish, nullptr)(context);
        }
    }

    bool disable_reorder{};
    bool fail_allocation{};
    bool fail_download{};
    void (*on_finish)(void*){};
    void* context{};
    std::vector<u8> memory;
    int clears{};
    int joins{};
    int ordered{};
    int reordered{};
    u64 cleared_bytes{};
};

Buffer::Buffer(Runtime& runtime, DAddr addr_, u64 size_)
    : addr{addr_}, size{size_}, tracker{size_} {
    if (runtime.fail_allocation) {
        throw std::runtime_error("no device memory");
    }
}

struct Policy {
    using Runtime = VideoCommon::Runtime;
    using Buffer = VideoCommon::Buffer;
};

template <class P>
struct BufferCache {
    using Runtime = typename P::Runtime;
    using Buffer = typename P::Buffer;
    using Async_Buffer = Staging;
    static constexpr u32 CACHING_PAGEBITS = 16;
    static constexpr u64 CACHING_PAGESIZE = u64{1} << CACHING_PAGEBITS;
    struct OverlapResult {
        boost::container::small_vector<BufferId, 16> ids;
        boost::container::small_vector<BufferId, 2> cut;
        DAddr begin;
        DAddr end;
        bool has_stream_leap = false;
    };
    struct Ring {
        void Push(Buffer&&, u64) { ++retired; }
        int retired{};
    };
    struct Tracker {
        template <typename Func>
        void ForEachDownloadRangeAndClear(DAddr addr, u64 size, Func&& func) {
            const std::vector<Interval> old = std::exchange(gpu, {});
            for (const Interval& range : old) {
                if (range.first >= addr && range.first + range.second <= addr + size) {
                    func(range.first, range.second);
                } else {
                    gpu.push_back(range);
                }
            }
        }
        void MarkRegionAsGpuModified(DAddr addr, u64 size) { gpu.emplace_back(addr, size); }
        std::vector<Interval> gpu;
    };
    struct Memory {
        void WriteBlockUnsafe(DAddr, const u8*, u64) { ++writes; }
        int writes{};
    };

    OverlapResult ResolveOverlaps(DAddr device_addr, u32 wanted_size);
    void JoinOverlap(BufferId new_buffer_id, BufferId overlap_id, bool accumulate_stream_score);
    BufferId CreateBuffer(DAddr device_addr, u32 wanted_size);
    void RecordUpload(Buffer& buffer, Async_Buffer& staging, std::span<const BufferCopy> copies);
    void DownloadBufferMemory(Buffer& buffer, DAddr device_addr, u64 size);
    void DownloadBufferMemory(Buffer& buffer) {
        DownloadBufferMemory(buffer, buffer.CpuAddr(), buffer.SizeBytes());
    }

    void SetPages(BufferId id, BufferId value) {
        const Buffer& buffer = slot_buffers[id];
        for (u64 page = buffer.addr >> CACHING_PAGEBITS;
             page < (buffer.addr + buffer.size) >> CACHING_PAGEBITS; ++page) {
            page_table[page] = value;
        }
        ++page_table_generation;
    }
    void Register(BufferId id) { SetPages(id, id); }
    void DeleteBuffer(BufferId id) {
        SetPages(id, BufferId{});
        slot_buffers.erase(id);
        ++deleted;
    }
    void RetireReplacedBuffers(std::span<const BufferId> ids) {
        for (const BufferId id : ids) {
            slot_buffers.erase(id);
        }
        ++retire_calls;
    }
    void TouchBuffer(Buffer&, BufferId) {}
    void MarkBufferContentChanged(Buffer&) {}
    void ClearDownload(DAddr, u64) {}
    static bool CoherenceGranulesActive() { return false; }
    template <typename Func>
    void ForEachGpuModifiedInRange(DAddr addr, u64 size, Func&& func) {
        func(addr, addr + size);
    }
    void AddGpuModifiedRange(DAddr addr, u64 size) {
        coherence_manager.gpu_ranges.emplace_back(addr, size);
    }
    void AddUncommittedGpuModifiedRange(DAddr addr, u64 size) {
        uncommitted.emplace_back(addr, size);
    }
    void MarkGpuWrite(DAddr addr, u64 size) {
        memory_tracker.MarkRegionAsGpuModified(addr, size);
        AddGpuModifiedRange(addr, size);
    }

    Runtime runtime;
    Common::SlotVector<Buffer> slot_buffers;
    std::vector<BufferId> page_table = std::vector<BufferId>(1U << 14);
    std::vector<BufferId> frame_created_buffers;
    Ring delayed_destruction_ring;
    Tracker memory_tracker;
    Memory device_memory;
    Coherence::Manager coherence_manager;
    std::vector<Interval> uncommitted;
    u64 page_table_generation = 1;
    int deleted{};
    int retire_calls{};
};

#include "buffer_replacement.inc"

} // namespace VideoCommon

namespace {
using namespace VideoCommon;
using Cache = BufferCache<Policy>;
constexpr u64 Page = Cache::CACHING_PAGESIZE;
constexpr DAddr Base = 0x1000000;
unsigned checks = 0;

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::logic_error(what);
    }
}

size_t Occupied(Cache& cache) {
    size_t count = 0;
    cache.slot_buffers.ForEachOccupied([&count](Buffer&) { ++count; });
    return count;
}

template <typename Func>
bool Throws(Func&& func) {
    try {
        func();
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

void AllocationFailureKeepsOldBuffers() {
    Cache cache;
    const BufferId left = cache.CreateBuffer(Base, Page);
    const BufferId right = cache.CreateBuffer(Base + 2 * Page, Page);
    const std::vector<BufferId> pages = cache.page_table;
    const u64 generation = cache.page_table_generation;
    cache.runtime.fail_allocation = true;
    Check(Throws([&] { (void)cache.CreateBuffer(Base, 4 * Page); }), "failure must propagate");
    Check(cache.page_table == pages && cache.page_table_generation == generation,
          "failed allocation changed the page table");
    Check(Occupied(cache) == 2, "failed allocation left a slot occupied");
    Check(!cache.slot_buffers[left].IsPicked() && !cache.slot_buffers[right].IsPicked(),
          "failed allocation left buffers picked");
    cache.runtime.fail_allocation = false;
    cache.runtime.cleared_bytes = 0;
    const BufferId joined = cache.CreateBuffer(Base, 4 * Page);
    Check(cache.runtime.joins == 2 && cache.retire_calls == 1, "retry must join both buffers");
    Check(cache.runtime.cleared_bytes == 2 * Page, "only the gaps are cleared");
    Check(Occupied(cache) == 1 && cache.page_table[Base >> 16] == joined, "retry must publish");
}

struct CutScene {
    CutScene() {
        big = cache.CreateBuffer(Base, static_cast<u32>(128_MiB));
        cache.frame_created_buffers.clear();
        cache.MarkGpuWrite(Base + 0x1000, 0x2000);
    }
    /// Shares one caching page with the big buffer, which is cut instead of joined.
    BufferId CreateAcrossEnd() {
        return cache.CreateBuffer(Base + 128_MiB - Page, static_cast<u32>(2 * Page));
    }
    Cache cache;
    BufferId big;
};

void DownloadFailureKeepsGpuData() {
    CutScene scene;
    Cache& cache = scene.cache;
    const std::vector<BufferId> pages = cache.page_table;
    const std::vector<Interval> gpu = cache.memory_tracker.gpu;
    cache.runtime.fail_download = true;
    Check(Throws([&] { (void)scene.CreateAcrossEnd(); }), "failure must propagate");
    Check(cache.page_table == pages && cache.deleted == 0, "failed download dropped the buffer");
    Check(!cache.slot_buffers[scene.big].IsPicked(), "failed download left the buffer picked");
    Check(cache.memory_tracker.gpu == gpu && cache.coherence_manager.gpu_ranges == gpu,
          "failed download lost track of GPU data");
    Check(cache.uncommitted == gpu, "failed download lost the pending readback");
    Check(cache.coherence_manager.readbacks.Serial() == 0, "failed download reported a write");
    Check(cache.delayed_destruction_ring.retired == 1 && Occupied(cache) == 1,
          "the unpublished buffer must be retired");
    cache.runtime.fail_download = false;
    (void)scene.CreateAcrossEnd();
    Check(cache.device_memory.writes == 1 && cache.memory_tracker.gpu.empty() &&
              cache.coherence_manager.gpu_ranges.empty() && cache.deleted == 1,
          "retry must download, then delete");
    std::vector<Interval> written;
    Check(cache.coherence_manager.readbacks.ForEachSince(
              0, 0, ~DAddr{}, 1,
              [&written](DAddr begin, DAddr end) { written.emplace_back(begin, end - begin); }) &&
              written == gpu,
          "textures must hear about the downloaded range");
}

void PageTableChangeRestarts() {
    CutScene scene;
    Cache& cache = scene.cache;
    cache.runtime.context = &scene;
    cache.runtime.on_finish = [](void* context) {
        CutScene& self = *static_cast<CutScene*>(context);
        self.cache.DeleteBuffer(self.big);
    };
    const BufferId id = scene.CreateAcrossEnd();
    Check(cache.deleted == 1, "a deleted candidate must not be deleted twice");
    Check(Occupied(cache) == 1 && cache.slot_buffers.contains(id), "one buffer must remain");
    Check(!cache.page_table[Base >> 16] && cache.page_table[(Base + 128_MiB) >> 16] == id,
          "the page table must describe the restarted placement");
}

void NewBufferIsClearedOnce() {
    for (const bool disable_reorder : {false, true}) {
        Cache cache;
        cache.runtime.disable_reorder = disable_reorder;
        const BufferId id = cache.CreateBuffer(Base, Page);
        Check(cache.runtime.clears == 1, "a new buffer must be cleared once");
        Check(cache.slot_buffers[id].tracker.IsUsed(0, Page) == disable_reorder,
              "only a clear recorded in order uses the buffer");
    }
}

void OrderedUploadHoldsLaterOnes() {
    Cache cache;
    Buffer& buffer = cache.slot_buffers[cache.CreateBuffer(Base, Page)];
    Staging staging;
    const std::array<BufferCopy, 1> whole{{{0, 0, 0x2000}}};
    const std::array<BufferCopy, 1> tail{{{0, 0x1000, 0x100}}};
    const std::array<BufferCopy, 1> other{{{0, 0x4000, 0x100}}};
    cache.RecordUpload(buffer, staging, whole);
    cache.RecordUpload(buffer, staging, tail);
    Check(cache.runtime.reordered == 2, "uploads to unused bytes move ahead");
    // A draw reads the first bytes: the upload of the whole range has to stay in order.
    buffer.MarkUsage(0, 0x100);
    cache.RecordUpload(buffer, staging, whole);
    Check(cache.runtime.ordered == 1, "an upload to used bytes stays in order");
    cache.RecordUpload(buffer, staging, tail);
    Check(cache.runtime.ordered == 2, "an upload moved ahead of an earlier one it overwrites");
    cache.RecordUpload(buffer, staging, other);
    Check(cache.runtime.reordered == 3, "other bytes still move ahead");
}
} // namespace

int main() {
    try {
        AllocationFailureKeepsOldBuffers();
        DownloadFailureKeepsGpuData();
        PageTableChangeRestarts();
        NewBufferIsClearedOnce();
        OrderedUploadHoldsLaterOnes();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
    std::printf("buffer_replacement: %u checks passed\n", checks);
    return 0;
}
