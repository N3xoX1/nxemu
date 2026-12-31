// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "yuzu_video_core/buffer_cache/copy_ranges.h"

using u32 = std::uint32_t;
using u64 = std::uint64_t;
using DAddr = u64;
using BufferId = u32;
constexpr BufferId NULL_BUFFER_ID = 0;
enum class TransferUse
{
    Other
};
struct Buffer
{
    bool IsInBounds(DAddr address, u32 size) const
    {
        return address >= begin && address <= end && size <= end - address;
    }
    u64 SizeBytes() const
    {
        return end - begin;
    }
    DAddr CpuAddr() const
    {
        return begin;
    }
    u32 Offset(DAddr address) const
    {
        return static_cast<u32>(address - begin);
    }
    bool AllPagesClean() const noexcept
    {
        return all_pages_clean;
    }
    bool CpuCleanChecked() const noexcept
    {
        return cpu_clean_checked;
    }
    void SetAllPagesClean() noexcept
    {
        all_pages_clean = true;
        cpu_clean_checked = true;
    }
    void SetCpuCleanChecked() noexcept
    {
        cpu_clean_checked = true;
    }
    void ClearCpuCleanChecked() noexcept
    {
        cpu_clean_checked = false;
    }
    DAddr begin{}, end{};
    bool all_pages_clean{};
    bool cpu_clean_checked{};
};
enum class ObtainBufferSynchronize
{
    None,
    FullSynchronize
};
enum class ObtainBufferOperation
{
    None,
    MarkAsWritten,
    DiscardWrite
};
using VideoCommon::BufferCopy;
using VideoCommon::ExtendCopy;
namespace boost::container
{
template <class T, size_t>
using small_vector = std::vector<T>;
}
struct Policy
{
    using Buffer = ::Buffer;
};
struct Notifications
{
    unsigned calls{};
    void Add(DAddr, u32)
    {
        ++calls;
    }
    void Subtract(DAddr, u32)
    {
        ++calls;
    }
    void Mark(DAddr address, u32 size)
    {
        ++calls;
        marked = {address, size};
    }
    std::pair<DAddr, u32> marked{};
    void InvalidateNativeReadRegion(DAddr, u32)
    {
        ++calls;
    }
    void MarkHostWrite(Buffer &)
    {
        ++calls;
    }
    template <class F>
    void ForEachUploadRange(DAddr, u32, F &&)
    {
        ++calls;
    }
    template <class F>
    void ForEachInRange(DAddr, u64, F &&)
    {
        ++calls;
    }
    bool HasCpuWork(DAddr, u64) const noexcept
    {
        return true;
    }
};
struct Binding
{
    DAddr device_addr{};
    u32 size{};
    BufferId buffer_id{};
    u32 write_begin{};
    u32 write_end{};
};
template <class P>
struct BufferCache
{
    using Buffer = typename P::Buffer;
    static constexpr u32 CACHING_PAGEBITS = 16;
    struct FindMemo
    {
        u64 page{~u64{0}};
        u64 deletions{};
        DAddr begin{};
        DAddr end{};
        BufferId buffer_id{};
    };
    std::array<FindMemo, 256> find_memos{};
    u64 buffer_deletions{0};
    std::array<BufferId, 4> page_table{};
    std::array<Buffer, 2> slot_buffers{};
    Notifications memory_tracker, device_memory, runtime, untracked_gpu_writes,
        gpu_writes, gpu_modified_ranges, uncommitted_gpu_modified_ranges;
    unsigned changed{}, uploads{}, cleared{};
    struct Transfers
    {
        void Add(TransferUse, u64) {}
    } transfers;
    void MarkBufferContentChanged(Buffer &, DAddr, u64)
    {
        ++changed;
    }
    void NoteGpuWrite(DAddr address, u64 size)
    {
        gpu_writes.Mark(address, static_cast<u32>(size));
    }
    void UploadMemory(Buffer &, u64, std::span<BufferCopy>)
    {
        ++uploads;
    }
    void ClearDownload(DAddr, u32)
    {
        ++cleared;
    }
    void NotifyDiscardedGpuWrite(DAddr, u64) {}
    void AddGpuModifiedRange(DAddr addr, u64 size)
    {
        gpu_modified_ranges.Add(addr, size);
    }
    void SubtractGpuModifiedRange(DAddr addr, u64 size)
    {
        gpu_modified_ranges.Subtract(addr, size);
    }
    template <typename Func>
    void ForEachGpuModifiedInRange(DAddr addr, u64 size, Func && func)
    {
        gpu_modified_ranges.ForEachInRange(addr, size, std::forward<Func>(func));
    }
    void AddUncommittedGpuModifiedRange(DAddr addr, u64 size)
    {
        uncommitted_gpu_modified_ranges.Add(addr, size);
    }
    void AddUntrackedGpuWrite(DAddr addr, u64 size)
    {
        untracked_gpu_writes.Add(addr, size);
    }
    void MarkWrittenBuffer(BufferId, DAddr, u32, bool tracked = false);
    void MarkWrittenWithoutReadback(BufferId, DAddr, u32);
    void MarkWrittenStorageBuffer(const Binding &, bool readback, bool tracked = false);
    bool SynchronizeBuffer(Buffer &, DAddr, u32, TransferUse, boost::container::small_vector<BufferCopy, 4> &);
    bool SynchronizeBuffer(Buffer & buffer, DAddr address, u32 size, TransferUse use)
    {
        boost::container::small_vector<BufferCopy, 4> copies;
        return SynchronizeBuffer(buffer, address, size, use, copies);
    }
    std::pair<Buffer *, u32> ObtainCPUBuffer(DAddr, u32, ObtainBufferSynchronize,
                                             ObtainBufferOperation);
    unsigned created{};
    BufferId FindBuffer(DAddr address, u32 size);
    BufferId CreateBuffer(DAddr, u32)
    {
        ++created;
        return 1;
    }
};
#include "find_buffer.inc"

void Require(bool condition)
{
    if (!condition) throw std::runtime_error("buffer cache bounds regression");
}
int main()
{
    BufferCache<Policy> cache;
    constexpr u64 end = 4ULL << 16;
    for (const auto address : std::array<u64, 5>{0, end, end + 1, 0x72253b2f2890ULL,
                                                 std::numeric_limits<u64>::max()})
    {
        Require(cache.FindBuffer(address, 1) == NULL_BUFFER_ID);
    }
    Require(cache.FindBuffer(1, 0) == NULL_BUFFER_ID);
    Require(cache.FindBuffer(end - 1, 2) == NULL_BUFFER_ID);
    Require(cache.FindBuffer(end - 32, std::numeric_limits<u32>::max()) == NULL_BUFFER_ID);
    Require(cache.created == 0);
    Require(cache.FindBuffer(end - 1, 1) == 1);
    Require(cache.FindBuffer(end - 65536, 65536) == 1);
    Require(cache.created == 2);
    cache.page_table[1] = 1;
    cache.slot_buffers[1] = {65536, 2 * 65536};
    Require(cache.FindBuffer(65536 + 4, 12) == 1);
    Require(cache.created == 2);
    Require(cache.FindBuffer(65536, 65537) == 1);
    Require(cache.created == 3);
    // The same rejection applies when the first page already has a cached buffer.
    cache.page_table.back() = 1;
    Require(cache.FindBuffer(end - 1, 2) == NULL_BUFFER_ID);
    Require(cache.created == 3);
    // Rejected ranges must never reach the finite memory-tracker table or post operations.
    const DAddr invalid = std::numeric_limits<u64>::max();
    Require(cache.SynchronizeBuffer(cache.slot_buffers[0], invalid, 16, TransferUse::Other));
    cache.MarkWrittenBuffer(NULL_BUFFER_ID, invalid, 16);
    cache.MarkWrittenWithoutReadback(NULL_BUFFER_ID, invalid, 16);
    for (const auto operation : {ObtainBufferOperation::MarkAsWritten,
                                 ObtainBufferOperation::DiscardWrite})
    {
        const auto [buffer, offset] = cache.ObtainCPUBuffer(
            invalid, 16, ObtainBufferSynchronize::FullSynchronize, operation);
        Require(buffer == &cache.slot_buffers[0] && offset == 0);
    }
    Require(cache.memory_tracker.calls == 0 && cache.device_memory.calls == 0);
    Require(cache.runtime.calls == 0 && cache.gpu_writes.calls == 0);
    Require(cache.untracked_gpu_writes.calls == 0 && cache.gpu_modified_ranges.calls == 0);
    Require(cache.uncommitted_gpu_modified_ranges.calls == 0);
    Require(cache.changed == 0 && cache.uploads == 0 && cache.cleared == 0);
    // Valid buffers still synchronize and publish writes normally.
    Require(cache.SynchronizeBuffer(cache.slot_buffers[1], 65536, 16, TransferUse::Other));
    cache.MarkWrittenBuffer(1, 65536, 16);
    Require(cache.memory_tracker.calls == 1 && cache.device_memory.calls == 1);
    Require(cache.changed == 1 && cache.runtime.calls == 1);
    // Without readback the GPU side still sees the write, but nothing is queued for the guest.
    cache.MarkWrittenWithoutReadback(1, 65536, 16);
    Require(cache.changed == 2 && cache.runtime.calls == 2);
    Require(cache.memory_tracker.calls == 1 && cache.device_memory.calls == 1);
    Require(cache.gpu_writes.calls == 1 && cache.gpu_modified_ranges.calls == 1);
    Require(cache.uncommitted_gpu_modified_ranges.calls == 1);
    // A storage buffer is only modified where its shader may write.
    Binding storage{.device_addr = 65536, .size = 4096, .buffer_id = 1, .write_begin = 64, .write_end = 80};
    cache.MarkWrittenStorageBuffer(storage, true);
    Require(cache.gpu_writes.calls == 2 &&
            cache.gpu_writes.marked == std::pair<DAddr, u32>(65536 + 64, 16));
    cache.MarkWrittenStorageBuffer(storage, false);
    Require(cache.gpu_writes.calls == 2 && cache.changed == 4);
    storage.write_begin = storage.write_end = storage.size;
    cache.MarkWrittenStorageBuffer(storage, true);
    Require(cache.gpu_writes.calls == 2 && cache.changed == 4);
}
