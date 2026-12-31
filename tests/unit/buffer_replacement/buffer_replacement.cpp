// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Failures while BufferCache replaces buffers, and the order of its uploads.

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdio>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/literals.h"
#include "common/scope_exit.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/buffer_cache/copy_ranges.h"
#include "yuzu_video_core/buffer_cache/overlap_placement.h"
#include "yuzu_video_core/buffer_cache/usage_tracker.h"
#include "yuzu_video_core/coherence/guest_readbacks.h"
#include "yuzu_video_core/frame_log.h"
#include "yuzu_video_core/memory_budget.h"
#include "yuzu_video_core/slot_vector.h"

namespace Core {
constexpr uint64_t DEVICE_PAGESIZE = 4096;
}
namespace Tegra {
struct MaxwellDeviceMemoryManager {
    static constexpr uint32_t AS_BITS = 34;
};
} // namespace Tegra

namespace VideoCommon {
using namespace Common::Literals;
using BufferId = Common::SlotId;
using Interval = std::pair<DAddr, uint64_t>;

namespace Coherence {
struct Manager {
    enum class RangeEvent { GuestDownload };
    template <typename Memory>
    void OnDeviceRange(Memory&, RangeEvent, DAddr, uint64_t) {}
    void SyncBufferGpuModifiedDevicePages(DAddr, uint64_t) {}
    void SubtractBufferGpuModifiedRangeDeferred(DAddr addr, uint64_t size) {
        std::vector<Interval> left;
        for (const auto& [begin, length] : gpu_ranges) {
            const DAddr end = begin + length;
            if (begin < addr) {
                left.emplace_back(begin, std::min(end, addr) - begin);
            }
            if (end > addr + size) {
                const DAddr rest = std::max(begin, addr + size);
                left.emplace_back(rest, end - rest);
            }
        }
        gpu_ranges = std::move(left);
    }
    GuestReadbacks& Readbacks() noexcept { return readbacks; }
    std::vector<Interval> gpu_ranges;
    GuestReadbacks readbacks;
};
} // namespace Coherence

struct Runtime;
struct Buffer {
    Buffer(Runtime& runtime, DAddr addr_, uint64_t size_);
    DAddr CpuAddr() const noexcept { return addr; }
    uint64_t SizeBytes() const noexcept { return size; }
    bool IsPicked() const noexcept { return picked; }
    void Pick() noexcept { picked = true; }
    void Unpick() noexcept { picked = false; }
    int StreamScore() const noexcept { return score; }
    void IncreaseStreamScore(int value) noexcept { score += value; }
    void MarkUsage(uint64_t offset, uint64_t bytes) noexcept;
    uint64_t LastUsageTick() const noexcept { return last_usage_tick; }
    uint64_t LRUTick() const noexcept { return lru_tick; }
    const uint8_t* Mapped() const noexcept { return mapped.data(); }

    DAddr addr;
    uint64_t size;
    bool picked{};
    int score{};
    UsageTracker tracker;
    Runtime* runtime{};
    uint64_t last_usage_tick{};
    uint64_t lru_tick{};
    std::vector<uint8_t> mapped; ///< Its memory, when the host can read it
    uint8_t content{}; ///< What the GPU last wrote, the same in every byte
};

struct Staging {
    int buffer{};
    uint64_t offset{};
    std::span<uint8_t> mapped_span;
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
    /// The staging buffer gets the bytes once the GPU is done with the copy
    void CopyBuffer(int staging, Buffer& buffer, std::span<const BufferCopy> copies, bool) {
        for (const BufferCopy& copy : copies) {
            readbacks.push_back({tick, staging, copy, buffer.content});
        }
    }
    void Complete() {
        completed = tick - 1;
        for (const Readback& readback : readbacks) {
            std::fill_n(deferred.at(readback.staging).begin() + readback.copy.dst_offset,
                        readback.copy.size, readback.content);
        }
        readbacks.clear();
    }
    uint64_t CurrentTick() const { return tick; }
    bool IsFree(uint64_t value) const { return value <= completed; }
    void Flush() { ++tick; }
    bool CanDirectDownload(const Buffer& buffer, uint64_t bytes) const {
        return !buffer.mapped.empty() && bytes <= max_direct_bytes;
    }
    uint64_t DirectDownloadTick(const Buffer& buffer) const { return buffer.LastUsageTick(); }
    void WaitForTick(uint64_t value) { waited_tick = value; }
    void ClearBuffer(Buffer&, uint32_t, uint64_t size, uint32_t) {
        ++clears;
        cleared_bytes += size;
    }
    bool ClearNewBuffer(Buffer&, uint32_t, uint64_t size) {
        if (disable_reorder) {
            return false;
        }
        ++clears;
        cleared_bytes += size;
        return true;
    }
    Staging DownloadStagingBuffer(uint64_t size, bool is_deferred = false) {
        if (fail_download) {
            throw std::runtime_error("no staging memory");
        }
        if (is_deferred) {
            const int id = ++last_staging;
            std::vector<uint8_t>& bytes = deferred[id];
            bytes.assign(size, 0xEE);
            return {.buffer = id, .mapped_span = bytes};
        }
        memory.assign(size, 0);
        return {.mapped_span = memory};
    }
    void FreeDeferredStagingBuffer(Staging& staging) { deferred.erase(staging.buffer); }
    void Finish() {
        ++finishes;
        if (finish_completes) {
            Flush();
            Complete();
        }
        if (on_finish) {
            std::exchange(on_finish, nullptr)(context);
        }
    }

    bool finish_completes{};
    bool disable_reorder{};
    bool fail_allocation{};
    bool fail_download{};
    void (*on_finish)(void*){};
    void* context{};
    std::vector<uint8_t> memory;
    struct Readback {
        uint64_t tick;
        int staging;
        BufferCopy copy;
        uint8_t content;
    };
    std::vector<Readback> readbacks;
    std::map<int, std::vector<uint8_t>> deferred;
    int last_staging{};
    uint64_t tick = 1;
    uint64_t completed{};
    int finishes{};
    uint64_t max_direct_bytes = 0x2000;
    uint64_t waited_tick{};
    int clears{};
    int joins{};
    int ordered{};
    int reordered{};
    uint64_t cleared_bytes{};
};

Buffer::Buffer(Runtime& runtime, DAddr addr_, uint64_t size_)
    : addr{addr_}, size{size_}, tracker{size_}, runtime{&runtime} {
    if (runtime.fail_allocation) {
        throw std::runtime_error("no device memory");
    }
}

void Buffer::MarkUsage(uint64_t offset, uint64_t bytes) noexcept {
    tracker.Track(offset, bytes);
    last_usage_tick = runtime->tick;
}

struct Policy {
    using Runtime = VideoCommon::Runtime;
    using Buffer = VideoCommon::Buffer;
};

enum class TransferUse { WaitedReadback, Readback };

/// The guest bytes written so far. By pages: some scenes write more than 100 MiB.
class WrittenBytes {
public:
    void Write(DAddr addr, const uint8_t* data, uint64_t size) {
        while (size > 0) {
            Page& page = pages[addr / PAGE_BYTES];
            const uint64_t offset = addr % PAGE_BYTES;
            const uint64_t part = std::min(size, PAGE_BYTES - offset);
            std::copy_n(data, part, page.data.begin() + offset);
            for (uint64_t i = offset; i < offset + part; ++i) {
                page.written.set(i);
            }
            addr += part;
            data += part;
            size -= part;
        }
    }
    bool contains(DAddr addr) const {
        const std::map<uint64_t, Page>::const_iterator it = pages.find(addr / PAGE_BYTES);
        return it != pages.end() && it->second.written.test(addr % PAGE_BYTES);
    }
    uint8_t at(DAddr addr) const {
        if (!contains(addr)) {
            throw std::out_of_range("this guest byte was never written");
        }
        return pages.at(addr / PAGE_BYTES).data[addr % PAGE_BYTES];
    }
    uint64_t size() const {
        uint64_t count = 0;
        for (const auto& [index, page] : pages) {
            count += page.written.count();
        }
        return count;
    }
    uint64_t Count(uint8_t value) const {
        uint64_t count = 0;
        for (const auto& [index, page] : pages) {
            for (uint64_t i = 0; i < PAGE_BYTES; ++i) {
                count += page.written.test(i) && page.data[i] == value;
            }
        }
        return count;
    }

private:
    static constexpr uint64_t PAGE_BYTES = 4096;
    struct Page {
        std::array<uint8_t, PAGE_BYTES> data{};
        std::bitset<PAGE_BYTES> written;
    };
    std::map<uint64_t, Page> pages;
};

template <class P>
struct BufferCache {
    using Runtime = typename P::Runtime;
    using Buffer = typename P::Buffer;
    using Async_Buffer = Staging;
    static constexpr uint32_t CACHING_PAGEBITS = 16;
    static constexpr uint64_t CACHING_PAGESIZE = uint64_t{1} << CACHING_PAGEBITS;
    static constexpr uint64_t BYTES_PER_PAGE = 4096;
    struct OverlapResult {
        boost::container::small_vector<BufferId, 16> ids;
        boost::container::small_vector<BufferId, 2> cut;
        DAddr begin;
        DAddr end;
        bool has_stream_leap = false;
    };
    struct Ring {
        void Push(Buffer&&, uint64_t) { ++retired; }
        void Tick(bool) { ++ticks; }
        int ticks{};
        int retired{};
    };
    struct Tracker {
        /// Pages the guest has written since their upload are left out
        template <typename Func>
        void ForEachTrackedRange(DAddr addr, uint64_t size, Func&& func) {
            DAddr begin = addr;
            const auto end_run = [&](DAddr end) {
                if (begin < end) {
                    func(begin, end - begin);
                }
            };
            for (const DAddr page : cpu_pages) {
                if (page >= begin && page < addr + size) {
                    end_run(page);
                    begin = page + BYTES_PER_PAGE;
                }
            }
            end_run(addr + size);
        }
        std::set<DAddr> cpu_pages;
    };
    struct Memory {
        void WriteBlockUnsafe(DAddr addr, const uint8_t* data, uint64_t size) {
            ++writes;
            bytes.Write(addr, data, size);
        }
        void WriteBlockForGpuReadback(DAddr addr, const uint8_t* data, uint64_t size) {
            WriteBlockUnsafe(addr, data, size);
        }
        int writes{};
        WrittenBytes bytes;
    };

    OverlapResult ResolveOverlaps(DAddr device_addr, uint32_t wanted_size);
    void JoinOverlap(BufferId new_buffer_id, BufferId overlap_id, bool accumulate_stream_score);
    BufferId CreateBuffer(DAddr device_addr, uint32_t wanted_size);
    void RecordUpload(Buffer& buffer, Async_Buffer& staging, std::span<const BufferCopy> copies);
    void DownloadBufferMemory(Buffer& buffer, DAddr device_addr, uint64_t size);
    void DownloadBufferMemory(Buffer& buffer) {
        DownloadBufferMemory(buffer, buffer.CpuAddr(), buffer.SizeBytes());
    }

    static constexpr bool READS_IN_PLACE = true;
    static constexpr uint64_t MAX_EVICTION_READBACK_BYTES = 64_MiB;
    static constexpr uint64_t EVICTION_WRITE_BACK_PER_FRAME = 8_MiB;
    struct EvictionReadback {
        BufferId id;
        uint64_t tick;
        uint64_t last_use_tick;
        uint64_t lru_tick;
        uint64_t size_bytes;
        Async_Buffer staging;
        boost::container::small_vector<BufferCopy, 4> copies;
    };
    bool CanReadInPlace(const Buffer& buffer, uint64_t size) const;
    static uint64_t LastUseTick(const Buffer& buffer);
    void RecordDownload(DAddr device_addr, uint64_t size);
    template <typename Func>
    void ForEachReadbackPages(DAddr device_addr, uint64_t size, Func&& func);
    uint64_t RunGarbageCollector(bool now = false);
    void TrimMemory(bool now);
    uint64_t EvictBuffer(BufferId buffer_id);
    bool IsEvictionQueued(BufferId buffer_id) const;
    bool QueueEvictionReadback(BufferId buffer_id, bool now = false);
    void CancelEvictionReadback(BufferId buffer_id);
    uint64_t FinishEvictionReadbacks(bool now = false);
    bool WriteEvictedData(const EvictionReadback& readback);

    void SetPages(BufferId id, BufferId value) {
        const Buffer& buffer = slot_buffers[id];
        for (uint64_t page = buffer.addr >> CACHING_PAGEBITS;
             page < (buffer.addr + buffer.size) >> CACHING_PAGEBITS; ++page) {
            page_table[page] = value;
        }
        ++page_table_generation;
    }
    void Register(BufferId id) { SetPages(id, id); }
    void DeleteBuffer(BufferId id) {
        std::erase_if(lru_cache.items, [id](const auto& item) { return item.second == id; });
        CancelEvictionReadback(id);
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
    void ClearDownload(DAddr, uint64_t) {}
    static bool CoherenceGranulesActive() { return false; }
    template <typename Func>
    void ForEachGpuModifiedInRange(DAddr addr, uint64_t size, Func&& func) {
        for (const auto& [begin, length] : coherence_manager.gpu_ranges) {
            const DAddr first = std::max(begin, addr);
            const DAddr last = std::min(begin + length, addr + size);
            if (first < last) {
                func(first, last);
            }
        }
    }
    void AddGpuModifiedRange(DAddr addr, uint64_t size) {
        coherence_manager.gpu_ranges.emplace_back(addr, size);
    }
    void AddUncommittedGpuModifiedRange(DAddr addr, uint64_t size) {
        uncommitted.emplace_back(addr, size);
    }
    void MarkGpuWrite(DAddr addr, uint64_t size) {
        AddGpuModifiedRange(addr, size);
    }

    Runtime runtime;
    Common::SlotVector<Buffer> slot_buffers;
    std::vector<BufferId> page_table = std::vector<BufferId>(1U << 14);
    std::vector<BufferId> frame_created_buffers;
    Ring delayed_destruction_ring;
    struct Transfers {
        void Add(TransferUse, uint64_t) {}
    } transfers;
    struct Reuploads {
        void RecordEviction(DAddr, uint64_t) {}
    } eviction_reuploads;
    MemoryBudget memory_levels{.minimum = 0, .expected = 50, .critical = 100, .emergency = 200};
    uint64_t total_used_memory{};
    struct Lru {
        template <typename Func>
        void ForEachItemBelow(uint64_t tick, Func&& func) {
            // The visitor deletes the buffers
            for (const auto& [last_use, id] : std::vector{items}) {
                if (last_use <= tick) {
                    func(id);
                }
            }
        }
        std::vector<std::pair<uint64_t, BufferId>> items;
    } lru_cache;
    MemoryTrim memory_trim;
    uint64_t frame_tick{};
    bool channel_state = true;
    std::deque<EvictionReadback> eviction_readbacks;
    uint64_t eviction_readback_bytes{};
    Tracker memory_tracker;
    Memory device_memory;
    Coherence::Manager coherence_manager;
    std::vector<Interval> uncommitted;
    uint64_t page_table_generation = 1;
    int deleted{};
    int retire_calls{};
};

#undef LOG_INFO
// As with a higher log level, where the arguments are not evaluated
#define LOG_INFO(channel, text, value) static_cast<void>(sizeof(value))
#include "buffer_replacement.inc"

} // namespace VideoCommon

namespace {
using namespace VideoCommon;
using Cache = BufferCache<Policy>;
constexpr uint64_t Page = Cache::CACHING_PAGESIZE;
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
    const uint64_t generation = cache.page_table_generation;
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
        big = cache.CreateBuffer(Base, static_cast<uint32_t>(128_MiB));
        cache.frame_created_buffers.clear();
        cache.MarkGpuWrite(Base + 0x1000, 0x2000);
    }
    /// Shares one caching page with the big buffer, which is cut instead of joined.
    BufferId CreateAcrossEnd() {
        return cache.CreateBuffer(Base + 128_MiB - Page, static_cast<uint32_t>(2 * Page));
    }
    Cache cache;
    BufferId big;
};

void DownloadFailureKeepsGpuData() {
    CutScene scene;
    Cache& cache = scene.cache;
    const std::vector<BufferId> pages = cache.page_table;
    const std::vector<Interval> gpu = cache.coherence_manager.gpu_ranges;
    cache.runtime.fail_download = true;
    Check(Throws([&] { (void)scene.CreateAcrossEnd(); }), "failure must propagate");
    Check(cache.page_table == pages && cache.deleted == 0, "failed download dropped the buffer");
    Check(!cache.slot_buffers[scene.big].IsPicked(), "failed download left the buffer picked");
    Check(cache.coherence_manager.gpu_ranges == gpu,
          "failed download lost track of GPU data");
    Check(cache.uncommitted == gpu, "failed download lost the pending readback");
    Check(cache.coherence_manager.readbacks.Serial() == 0, "failed download reported a write");
    Check(cache.delayed_destruction_ring.retired == 1 && Occupied(cache) == 1,
          "the unpublished buffer must be retired");
    cache.runtime.fail_download = false;
    (void)scene.CreateAcrossEnd();
    Check(cache.device_memory.writes == 1 && cache.coherence_manager.gpu_ranges.empty() && cache.deleted == 1,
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

/// A buffer whose bytes 0x1100 to 0x3000 the GPU wrote, with its readback on the way
struct EvictionScene {
    EvictionScene() {
        id = cache.CreateBuffer(Base, Page);
        Written().content = 0x11;
        Written().MarkUsage(0x1100, 0x1F00);
        cache.MarkGpuWrite(Base + 0x1100, 0x1F00);
        cache.runtime.Flush();
        queued = cache.QueueEvictionReadback(id);
        cache.runtime.Flush();
    }
    Buffer& Written() { return cache.slot_buffers[id]; }
    /// Guest bytes holding `value`
    size_t GuestBytes(uint8_t value) {
        return cache.device_memory.bytes.Count(value);
    }
    void Finish(uint64_t evicted, const char* what) {
        cache.runtime.Complete();
        Check(cache.FinishEvictionReadbacks() == evicted, what);
        Check(cache.eviction_readbacks.empty() && cache.eviction_readback_bytes == 0 &&
                  cache.runtime.deferred.empty(),
              "a finished readback must free its memory");
        Check(cache.runtime.finishes == 0, "an eviction waited for the GPU");
    }
    Cache cache;
    BufferId id;
    bool queued{};
};

void EvictionDoesNotWait() {
    EvictionScene scene;
    Cache& cache = scene.cache;
    Check(scene.queued && cache.IsEvictionQueued(scene.id), "GPU data must be copied first");
    Check(cache.FinishEvictionReadbacks() == 0 && cache.deleted == 0,
          "the buffer must stay until its copy is done");
    scene.Finish(Page, "an unused buffer must be evicted");
    Check(cache.deleted == 1 && Occupied(cache) == 0, "the buffer must be gone");
    Check(scene.GuestBytes(0x11) == 0x1F00 && cache.device_memory.bytes.size() == 0x1F00,
          "guest memory must hold what the GPU wrote, and nothing else");
    Check(cache.coherence_manager.gpu_ranges.empty(), "no GPU data must be left");
    Check(cache.coherence_manager.readbacks.Serial() != 0, "textures must hear about it");
}

void BufferUsedAgainStays() {
    EvictionScene scene;
    scene.Written().content = 0x22;
    scene.Written().MarkUsage(0x1100, 0x1F00);
    scene.Finish(0, "a buffer used since must stay");
    Check(scene.cache.deleted == 0 && scene.cache.device_memory.writes == 0,
          "an old copy must not reach guest memory");
    Check(scene.cache.coherence_manager.gpu_ranges.size() == 1, "its GPU data still counts");

    EvictionScene bound;
    bound.Written().lru_tick = 5;
    bound.Finish(0, "a buffer bound since must stay");
}

void GuestWriteWins() {
    EvictionScene scene;
    // The guest wrote the page at 0x2000: its bytes are newer than the copy
    scene.cache.coherence_manager.SubtractBufferGpuModifiedRangeDeferred(Base + 0x2000, 0x1000);
    scene.cache.memory_tracker.cpu_pages.insert(Base + 0x2000);
    scene.Finish(Page, "the buffer must still be evicted");
    Check(scene.GuestBytes(0x11) == 0xF00, "only the other page is written");
    Check(!scene.cache.device_memory.bytes.contains(Base + 0x2000), "a guest write was lost");
}

void SmallReadsNeedNoCopy() {
    Cache cache;
    const BufferId id = cache.CreateBuffer(Base, Page);
    Buffer& buffer = cache.slot_buffers[id];
    buffer.mapped.assign(buffer.SizeBytes(), 0x33);
    cache.runtime.tick = 3;
    buffer.MarkUsage(0x100, 0x200);
    cache.runtime.tick = 9;
    cache.MarkGpuWrite(Base + 0x100, 0x200);
    cache.DownloadBufferMemory(buffer);
    Check(cache.runtime.finishes == 0 && cache.runtime.waited_tick == 3,
          "only the commands that used the buffer are waited for");
    Check(cache.device_memory.bytes.size() == 0x200 &&
              cache.device_memory.bytes.at(Base + 0x100) == 0x33,
          "guest memory must hold what the GPU wrote");
    Check(cache.coherence_manager.gpu_ranges.empty(), "no GPU data must be left");

    cache.MarkGpuWrite(Base + 0x100, 0x200);
    Check(!cache.QueueEvictionReadback(id), "a small read is not worth a copy");
    cache.MarkGpuWrite(Base, 0x3000);
    Check(cache.QueueEvictionReadback(id), "a large one is still copied");
    cache.DownloadBufferMemory(buffer);
    Check(cache.runtime.finishes == 1, "a large read still waits for its copy");
}

void EveryCopyReachesTheGuest() {
    // Many pieces apart from each other: each one is found in its own copy
    constexpr uint64_t Step = 0x2000;
    constexpr uint64_t Pieces = 64;
    Cache cache;
    const BufferId id = cache.CreateBuffer(Base, static_cast<uint32_t>(Step * Pieces));
    Buffer& buffer = cache.slot_buffers[id];
    buffer.content = 0x44;
    for (uint64_t piece = 0; piece < Pieces; ++piece) {
        cache.MarkGpuWrite(Base + piece * Step + 0x40, 0x100);
    }
    Check(cache.QueueEvictionReadback(id), "the pieces are copied first");
    cache.runtime.Flush();
    // The guest took one of them back, and a part of another
    cache.coherence_manager.SubtractBufferGpuModifiedRangeDeferred(Base + 5 * Step, 0x1000);
    cache.coherence_manager.SubtractBufferGpuModifiedRangeDeferred(Base + 9 * Step, 0x80);
    cache.runtime.Complete();
    Check(cache.FinishEvictionReadbacks() == Step * Pieces, "the buffer must be evicted");
    Check(cache.device_memory.bytes.size() == (Pieces - 1) * 0x100 - 0x40,
          "guest memory must get every other piece");
    Check(!cache.device_memory.bytes.contains(Base + 5 * Step + 0x40) &&
              !cache.device_memory.bytes.contains(Base + 9 * Step + 0x40) &&
              cache.device_memory.bytes.at(Base + 9 * Step + 0x80) == 0x44 &&
              cache.device_memory.bytes.at(Base + 63 * Step + 0x13F) == 0x44,
          "and only what the GPU still owns");

    // Written again since, next to a copy: the old copy is not enough
    Cache changed;
    const BufferId other = changed.CreateBuffer(Base, Page);
    changed.MarkGpuWrite(Base + 0x1000, 0x100);
    changed.MarkGpuWrite(Base + 0x5000, 0x100);
    Check(changed.QueueEvictionReadback(other), "two pieces are copied");
    changed.runtime.Flush();
    changed.coherence_manager.gpu_ranges = {{Base + 0x1000, 0x100}, {Base + 0x5000, 0x200}};
    changed.runtime.Complete();
    Check(changed.FinishEvictionReadbacks() == 0 && changed.deleted == 0,
          "a range past its copy keeps the buffer");
}

void DeletedBufferIsForgotten() {
    EvictionScene scene;
    scene.cache.DeleteBuffer(scene.id);
    const BufferId reused = scene.cache.CreateBuffer(Base, Page);
    Check(reused == scene.id, "the test needs the same slot");
    scene.Finish(0, "a reused slot must not be evicted");
    Check(scene.cache.slot_buffers.contains(reused) && scene.cache.device_memory.writes == 0,
          "the copy of a deleted buffer was written back");
}

void FullQueueWaitsForItsTurn() {
    Cache cache;
    const auto written = [&cache](DAddr addr) {
        const BufferId id = cache.CreateBuffer(addr, static_cast<uint32_t>(48_MiB));
        cache.frame_created_buffers.clear();
        cache.MarkGpuWrite(addr, 48_MiB);
        return id;
    };
    const BufferId first = written(Base);
    const BufferId second = written(Base + 128_MiB);
    cache.total_used_memory = 150;
    Check(cache.QueueEvictionReadback(first) && cache.eviction_readbacks.size() == 1,
          "the first readback fits");
    Check(cache.QueueEvictionReadback(second) && cache.eviction_readbacks.size() == 1,
          "a buffer that does not fit must stay, not wait for the GPU");
    cache.total_used_memory = 200;
    Check(!cache.QueueEvictionReadback(second), "nearly out of memory: evict it now");
    const BufferId clean = cache.CreateBuffer(Base + 256_MiB, Page);
    Check(!cache.QueueEvictionReadback(clean), "a buffer without GPU data goes at once");
}

struct TrimScene {
    // More than an eviction pass takes, and more to read back than the queue holds
    static constexpr uint64_t Clean = 200;
    static constexpr uint64_t WrittenBuffers = 3;
    static constexpr DAddr WrittenBase = Base + 128_MiB;

    TrimScene() {
        cache.frame_tick = 1000;
        for (uint64_t index = 0; index < Clean; ++index) {
            Add(Base + index * Page, Page, 900);
        }
        for (uint64_t index = 0; index < WrittenBuffers; ++index) {
            const DAddr addr = WrittenBase + index * 48_MiB;
            const BufferId id = Add(addr, 48_MiB, 980);
            cache.slot_buffers[id].content = static_cast<uint8_t>(0x51 + index);
            cache.MarkGpuWrite(addr, 0x1000);
            cache.MarkGpuWrite(addr + 0x2000, 40_MiB);
        }
        in_use = Add(Base + 512_MiB, Page, 995);
    }
    BufferId Add(DAddr addr, uint64_t size, uint64_t last_use) {
        const BufferId id = cache.CreateBuffer(addr, static_cast<uint32_t>(size));
        cache.frame_created_buffers.clear();
        cache.lru_cache.items.emplace_back(last_use, id);
        return id;
    }
    void CheckEnd() {
        Check(cache.lru_cache.items.size() == 1 && cache.slot_buffers.contains(in_use),
              "only a buffer of the last frames must stay");
        for (uint64_t index = 0; index < WrittenBuffers; ++index) {
            Check(cache.device_memory.bytes.at(WrittenBase + index * 48_MiB + 0x2000) ==
                      0x51 + index,
                  "what the GPU wrote must reach the guest");
        }
        Check(cache.eviction_readbacks.empty(), "every readback must be over");
    }
    Cache cache;
    BufferId in_use;
};

void TrimFreesAllAtOnceWhilePaused() {
    TrimScene scene;
    scene.cache.runtime.finish_completes = true;
    scene.cache.TrimMemory(true);
    scene.CheckEnd();
    Check(!scene.cache.memory_trim.IsActive() && scene.cache.delayed_destruction_ring.ticks == 1,
          "nothing may wait for the next frame");

    Cache homebrew;
    homebrew.channel_state = false;
    homebrew.TrimMemory(true);
    Check(homebrew.runtime.finishes == 0, "no channel, no buffer");
}

void TrimTakesBuffersLargerThanTheQueue() {
    for (const bool paused : {false, true}) {
        Cache cache;
        cache.frame_tick = 1000;
        cache.runtime.finish_completes = true;
        const BufferId id = cache.CreateBuffer(Base, static_cast<uint32_t>(96_MiB));
        cache.frame_created_buffers.clear();
        cache.lru_cache.items.emplace_back(900, id);
        cache.slot_buffers[id].content = 0x5a;
        cache.MarkGpuWrite(Base, 80_MiB);
        cache.TrimMemory(paused);
        if (!paused) {
            cache.RunGarbageCollector();
        }
        Check(cache.slot_buffers.contains(id) != paused, "it goes only when a wait holds no frame");
        Check(!paused || cache.device_memory.bytes.at(Base) == 0x5a, "it is written back first");
    }
}

void TrimIsSpreadOverFrames() {
    TrimScene scene;
    Cache& cache = scene.cache;
    cache.TrimMemory(false);
    Check(cache.deleted == 0, "nothing goes in the middle of a frame");
    int frames = 0;
    for (int before = 0; cache.memory_trim.IsActive() && frames < 100; ++frames) {
        cache.RunGarbageCollector();
        ++cache.frame_tick;
        Check(cache.deleted - before <= 65, "a frame only frees a few");
        before = cache.deleted;
        cache.runtime.Flush();
        cache.runtime.Complete();
    }
    scene.CheckEnd();
    Check(frames > 4 && frames < 20, "it takes several frames, then ends");
    Check(cache.runtime.finishes == 0, "no frame waits for the GPU");
}

void WriteBacksAreSpread() {
    Cache cache;
    cache.total_used_memory = 60;
    for (uint64_t index = 0; index < 4; ++index) {
        const DAddr addr = Base + index * 8_MiB;
        const BufferId id = cache.CreateBuffer(addr, static_cast<uint32_t>(6_MiB));
        cache.frame_created_buffers.clear();
        cache.MarkGpuWrite(addr, 6_MiB);
        Check(cache.QueueEvictionReadback(id), "the queue has room");
    }
    cache.runtime.Flush();
    cache.runtime.Complete();
    Check(cache.FinishEvictionReadbacks() == 6_MiB, "one frame writes back 8 MiB at most");
    cache.total_used_memory = 150;
    Check(cache.FinishEvictionReadbacks() == 18_MiB, "nearly out of memory: all of them");
}
} // namespace

int main() {
    try {
        AllocationFailureKeepsOldBuffers();
        DownloadFailureKeepsGpuData();
        PageTableChangeRestarts();
        NewBufferIsClearedOnce();
        OrderedUploadHoldsLaterOnes();
        EvictionDoesNotWait();
        BufferUsedAgainStays();
        GuestWriteWins();
        SmallReadsNeedNoCopy();
        EveryCopyReachesTheGuest();
        DeletedBufferIsForgotten();
        FullQueueWaitsForItsTurn();
        TrimFreesAllAtOnceWhilePaused();
        TrimTakesBuffersLargerThanTheQueue();
        TrimIsSpreadOverFrames();
        WriteBacksAreSpread();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
    std::printf("buffer_replacement: %u checks passed\n", checks);
    return 0;
}
