// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

#include "module_common/log.h"
#include "yuzu_common/address_space.h"
#include "yuzu_common/address_space.inc"
#include "common/alignment.h"
#include "yuzu_video_core/coalesced_memory_copy.h"
#include "yuzu_video_core/differential_memory_copy.h"
#include "yuzu_video_core/parallel_readback_copy.h"
#include "common/asserts.h"
#include "common/div_ceil.h"
#include "common/scope_exit.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include <nxemu-module-spec/operating_system.h>

#include "yuzu_video_core/coherence/manager.h"
#include "host1x/gpu_device_memory_manager.h"
#include "rasterizer_interface.h"
#include "device_memory_manager.h"

namespace {
// Games and readbacks can name the same unmapped range on every frame. Returns the occurrence
// number when it should be logged: the first 32, then one in 1024. Returns 0 otherwise.
uint64_t CountUnmapped(std::atomic<uint64_t>& count) {
    const uint64_t occurrence = count.fetch_add(1, std::memory_order_relaxed) + 1;
    return occurrence <= 32 || (occurrence - 1) % 1024 == 0 ? occurrence : 0;
}
std::atomic<uint64_t> unmapped_reads{0};
std::atomic<uint64_t> unmapped_writes{0};
} // Anonymous namespace

namespace Core
{
namespace
{
class MultiAddressContainer
{
public:
    MultiAddressContainer() = default;
    ~MultiAddressContainer() = default;

    void GatherValues(uint32_t start_entry, Common::ScratchBuffer<uint32_t>& buffer)
    {
        buffer.resize(8);
        buffer.resize(0);
        size_t index = 0;
        const auto add_value = [&](uint32_t value)
        {
            buffer.resize(index + 1);
            buffer[index++] = value;
        };

        uint32_t iter_entry = start_entry;
        Entry* current = &storage[iter_entry - 1];
        add_value(current->value);
        while (current->next_entry != 0)
        {
            iter_entry = current->next_entry;
            current = &storage[iter_entry - 1];
            add_value(current->value);
        }
    }

    uint32_t Register(uint32_t value)
    {
        return RegisterImplementation(value);
    }

    void Register(uint32_t value, uint32_t start_entry)
    {
        uint32_t entry_id = RegisterImplementation(value);
        uint32_t iter_entry = start_entry;
        Entry* current = &storage[iter_entry - 1];
        while (current->next_entry != 0)
        {
            iter_entry = current->next_entry;
            current = &storage[iter_entry - 1];
        }
        current->next_entry = entry_id;
    }

    std::pair<bool, uint32_t> Unregister(uint32_t value, uint32_t start_entry)
    {
        uint32_t iter_entry = start_entry;
        Entry* previous{};
        Entry* current = &storage[iter_entry - 1];
        Entry* next{};
        bool more_than_one_remaining = false;
        uint32_t result_start{start_entry};
        size_t count = 0;
        while (current->value != value)
        {
            count++;
            previous = current;
            iter_entry = current->next_entry;
            current = &storage[iter_entry - 1];
        }
        // Find next
        uint32_t next_entry = current->next_entry;
        if (next_entry != 0)
        {
            next = &storage[next_entry - 1];
            more_than_one_remaining = next->next_entry != 0 || previous != nullptr;
        }
        if (previous)
        {
            previous->next_entry = next_entry;
        }
        else
        {
            result_start = next_entry;
        }
        free_entries.emplace_back(iter_entry);
        return std::make_pair(more_than_one_remaining || count > 1, result_start);
    }

    uint32_t ReleaseEntry(uint32_t start_entry)
    {
        Entry* current = &storage[start_entry - 1];
        free_entries.emplace_back(start_entry);
        return current->value;
    }

private:
    uint32_t RegisterImplementation(uint32_t value)
    {
        uint32_t entry_id = GetNewEntry();
        Entry& entry = storage[entry_id - 1];
        entry.next_entry = 0;
        entry.value = value;
        return entry_id;
    }
    uint32_t GetNewEntry()
    {
        if (!free_entries.empty())
        {
            uint32_t result = free_entries.front();
            free_entries.pop_front();
            return result;
        }
        storage.emplace_back();
        uint32_t new_entry = static_cast<uint32_t>(storage.size());
        return new_entry;
    }

    struct Entry
    {
        uint32_t next_entry{};
        uint32_t value{};
    };

    std::deque<Entry> storage;
    std::deque<uint32_t> free_entries;
};

struct EmptyAllocator {
    EmptyAllocator([[maybe_unused]] DAddr address) {}
};
} // namespace

template <typename DTraits>
struct DeviceMemoryManagerAllocator 
{
    static constexpr size_t device_virtual_bits = DTraits::device_virtual_bits;
    static constexpr DAddr first_address = 1ULL << DEVICE_PAGEBITS;
    static constexpr DAddr max_device_area = 1ULL << device_virtual_bits;

    DeviceMemoryManagerAllocator() : 
        main_allocator(first_address) 
    {
    }

    Common::FlatAllocator<DAddr, 0, device_virtual_bits> main_allocator;
    MultiAddressContainer multi_dev_address;

    /// Returns true when vaddr -> vaddr+size is fully contained in the buffer
    template <bool pin_area>
    [[nodiscard]] bool IsInBounds(uint64_t addr, uint64_t size) const noexcept
    {
        return addr >= 0 && addr + size <= max_device_area;
    }

    /// The main allocator hands out new space until it reaches the end. A range the game frees and
    /// maps again every frame would then climb through the address space, and the caches keyed by
    /// device address would see new memory each time. Freed blocks wait here for an allocation of
    /// the same size first.
    static constexpr size_t max_recycled_bytes = size_t{1} << 30;
    static constexpr size_t max_recycled_blocks = 1024;

    std::mutex recycle_mutex;
    std::deque<std::pair<DAddr, size_t>> recycled; ///< Oldest first
    size_t recycled_bytes = 0;

    DAddr Allocate(size_t size)
    {
        std::scoped_lock lock(recycle_mutex);
        const auto it = std::find_if(recycled.rbegin(), recycled.rend(), [size](const auto & block) { return block.second == size; });
        if (it != recycled.rend())
        {
            const DAddr address = it->first;
            recycled.erase(std::next(it).base());
            recycled_bytes -= size;
            return address;
        }
        DAddr address = main_allocator.Allocate(size);
        if (address == 0 && !recycled.empty())
        {
            // The space is full: the blocks kept here may make room
            ReleaseRecycled(0, 0);
            address = main_allocator.Allocate(size);
        }
        return address;
    }

    void AllocateFixed(DAddr b_address, size_t b_size)
    {
        std::scoped_lock lock(recycle_mutex);
        // A block kept here must not be handed out over the fixed range
        ReleaseRecycled(0, 0);
        main_allocator.AllocateFixed(b_address, b_size);
    }

    void Free(DAddr b_address, size_t b_size)
    {
        std::scoped_lock lock(recycle_mutex);
        recycled.emplace_back(b_address, b_size);
        recycled_bytes += b_size;
        ReleaseRecycled(max_recycled_bytes, max_recycled_blocks);
    }

    void Serialize(Common::StateArchive & ar)
    {
        std::scoped_lock lock(recycle_mutex);
        ar(main_allocator, recycled, recycled_bytes);
    }

private:
    /// Returns the oldest blocks to the main allocator until the limits hold.
    void ReleaseRecycled(size_t max_bytes, size_t max_blocks)
    {
        while (!recycled.empty() && (recycled_bytes > max_bytes || recycled.size() > max_blocks))
        {
            const auto [address, size] = recycled.front();
            recycled.pop_front();
            recycled_bytes -= size;
            main_allocator.Free(address, size);
        }
    }
};

template <typename Traits>
DeviceMemoryManager<Traits>::DeviceMemoryManager(const IDeviceMemory & device_memory_) :
    backing_memory{device_memory_},
    physical_base{reinterpret_cast<const uintptr_t>(device_memory_.BackingBasePointer())},
    device_inter{nullptr}
{
    compressed_physical_ptr.resize_lazy(device_as_size >> DEVICE_PAGEBITS);
    compressed_device_addr.resize_lazy(
        Common::AlignUp(device_memory_.BackingSize(), DEVICE_PAGESIZE) >> DEVICE_PAGEBITS);
    cpu_backing_address.resize_lazy(device_as_size >> DEVICE_PAGEBITS);
    impl = std::make_unique<DeviceMemoryManagerAllocator<Traits>>();
    cached_pages = std::make_unique<CachedPages>();
    read_cached_pages = std::make_unique<CachedPages>();

    // Fresh VirtualBuffer pages are zero-filled: the initial address space is
    // one unmapped run. Only nonempty boundary words need a summary bit.
    size_t entries = device_as_size >> page_bits;
    for (Common::VirtualBuffer<uint64_t>& level : continuity_boundaries)
    {
        entries = (entries + 63) / 64;
        level.resize(entries);
    }
}

template <typename Traits>
DeviceMemoryManager<Traits>::~DeviceMemoryManager() = default;

template <typename Traits>
void DeviceMemoryManager<Traits>::BindInterface(DeviceInterface* device_inter_)
{
    device_inter = device_inter_;
}

template <typename Traits>
DAddr DeviceMemoryManager<Traits>::Allocate(size_t size)
{
    return impl->Allocate(size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::AllocateFixed(DAddr start, size_t size)
{
    return impl->AllocateFixed(start, size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Free(DAddr start, size_t size)
{
    impl->Free(start, size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::SetContinuityBoundary(size_t page, bool boundary)
{
    for (Common::VirtualBuffer<uint64_t>& level : continuity_boundaries)
    {
        const size_t index = page >> 6;
        const uint64_t mask = uint64_t{1} << (page & 63);
        const uint64_t before = level[index];
        const uint64_t after = boundary ? before | mask : before & ~mask;
        if (before == after)
        {
            break;
        }
        level[index] = after;
        if ((before != 0) == (after != 0))
        {
            break;
        }
        page = index;
        boundary = after != 0;
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdateContinuityBoundary(size_t page)
{
    if (page == 0 || page == (device_as_size >> page_bits))
    {
        return;
    }
    const uint32_t left = compressed_physical_ptr[page - 1];
    const uint32_t right = compressed_physical_ptr[page];
    const bool continuous = (left == 0 && right == 0) ||
                            (left != 0 && right != 0 && right == left + 1U);
    SetContinuityBoundary(page, !continuous);
}

template <typename Traits>
size_t DeviceMemoryManager<Traits>::NextContinuityBoundary(size_t first_page, size_t end_page) const
{
    if (first_page >= end_page)
    {
        return end_page;
    }
    size_t bit = first_page;
    for (size_t level = 0; level < continuity_levels; ++level)
    {
        const size_t index = bit >> 6;
        const uint64_t word = continuity_boundaries[level][index] & (~uint64_t{0} << (bit & 63));
        if (word != 0)
        {
            bit = (index << 6) + std::countr_zero(word);
            while (level != 0)
            {
                --level;
                bit = (bit << 6) + std::countr_zero(continuity_boundaries[level][bit]);
            }
            return std::min(bit, end_page);
        }
        bit = index + 1;
        if ((bit << (6 * (level + 1))) >= end_page)
        {
            return end_page;
        }
    }
    return end_page;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Map(DAddr address, uint64_t virtual_address, size_t size, Asid asid, bool /*track*/)
{
    IMemory * process_memory = GetRegisteredProcess(asid);
    size_t start_page_d = address >> DEVICE_PAGEBITS;
    size_t num_pages = Common::AlignUp(size, DEVICE_PAGESIZE) >> DEVICE_PAGEBITS;
    if (VideoCommon::Coherence::Manager* cm =
            coherence_manager.load(std::memory_order_acquire)) [[unlikely]] {
        cm->OnMappingChanged();
    }
    if (InPlaceReadsEnabled())
    {
        // Holds protect the CPU page behind each device page: release them before it changes
        if (device_inter != nullptr)
        {
            device_inter->WaitInPlaceReads(address, size);
        }
        ForEachPage(address, size, [this](uint64_t page) { ClearPageBit(excluded_pages, page); });
    }
    // Queued releases, and a batch another thread is applying, must reach the pages they were
    // queued for: no batch is applied until the new backing is in place
    std::unique_lock<Common::NamedMutex> release_lk = LockReleasesForMappingChange();
    DetachReadCachedHolds(address, size);
    std::optional<Common::ScopedRangeLock> counter_lk(std::in_place, counter_guard, address, size);
    MoveCachedWatches(address, size, false);
    std::unique_lock lk(mapping_guard);
    ++dependency_mapping_revision;
    for (size_t i = 0; i < num_pages; i++)
    {
        const uint64_t new_vaddress = virtual_address + i * DEVICE_PAGESIZE;
        uint8_t* ptr = process_memory->GetPointerSilent(new_vaddress);
        if (ptr == nullptr) [[unlikely]]
        {
            compressed_physical_ptr[start_page_d + i] = 0;
            SetCPUBacking(start_page_d + i, 0);
            UpdateContinuityBoundary(start_page_d + i);
            continue;
        }
        uint32_t phys_addr = static_cast<uint32_t>(GetRawPhysicalAddr(ptr) >> DEVICE_PAGEBITS) + 1U;
        compressed_physical_ptr[start_page_d + i] = phys_addr;
        UpdateContinuityBoundary(start_page_d + i);
        InsertCPUBacking(start_page_d + i, new_vaddress, asid);
        const uint32_t base_dev = compressed_device_addr[phys_addr - 1U];
        const uint32_t new_dev = static_cast<uint32_t>(start_page_d + i);
        if (base_dev == 0) [[likely]]
        {
            compressed_device_addr[phys_addr - 1U] = new_dev;
            continue;
        }
        uint32_t start_id = base_dev & MULTI_MASK;
        if ((base_dev >> MULTI_FLAG_BITS) == 0)
        {
            start_id = impl->multi_dev_address.Register(base_dev);
            compressed_device_addr[phys_addr - 1U] = MULTI_FLAG | start_id;
        }
        impl->multi_dev_address.Register(new_dev, start_id);
        if (VideoCommon::Coherence::Manager* cm =
                coherence_manager.load(std::memory_order_acquire)) [[unlikely]] {
            cm->OnAliasMapped(phys_addr - 1U);
        }
    }
    if (num_pages != 0)
    {
        UpdateContinuityBoundary(start_page_d + num_pages);
    }
    lk.unlock();
    MoveCachedWatches(address, size, true);
    counter_lk.reset();
    release_lk.unlock();
    if (device_inter != nullptr)
    {
        // The caches may have synchronized these pages while nothing backed them. Their contents
        // are unknown and the guest pages were never write protected, start over.
        VideoCommon::Coherence::Manager::ScopedMappingInvalidation mapping_invalidation;
        device_inter->InvalidateRegion(address, size);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Unmap(DAddr address, size_t size)
{
    size_t start_page_d = address >> DEVICE_PAGEBITS;
    size_t num_pages = Common::AlignUp(size, DEVICE_PAGESIZE) >> DEVICE_PAGEBITS;
    if (VideoCommon::Coherence::Manager* cm =
            coherence_manager.load(std::memory_order_acquire)) [[unlikely]] {
        cm->OnDeviceRange(*this, VideoCommon::Coherence::Manager::RangeEvent::Unmap, address, size);
    }
    {
        VideoCommon::Coherence::Manager::ScopedMappingInvalidation mapping_invalidation;
        device_inter->InvalidateRegion(address, size);
    }
    device_inter->WaitInPlaceReads(address, size);
    // After the invalidation: the caches queue nothing more for the region, and what they
    // queued before, even a batch another thread is applying, must reach the pages it was
    // queued for
    std::unique_lock<Common::NamedMutex> release_lk = LockReleasesForMappingChange();
    DetachReadCachedHolds(address, size);
    Common::ScopedRangeLock counter_lk(counter_guard, address, size);
    MoveCachedWatches(address, size, false);
    std::scoped_lock lk(mapping_guard);
    ++dependency_mapping_revision;
    for (size_t i = 0; i < num_pages; i++)
    {
        uint32_t phys_addr = compressed_physical_ptr[start_page_d + i];
        compressed_physical_ptr[start_page_d + i] = 0;
        SetCPUBacking(start_page_d + i, 0);
        UpdateContinuityBoundary(start_page_d + i);
        if (phys_addr != 0) [[likely]]
        {
            const uint32_t base_dev = compressed_device_addr[phys_addr - 1U];
            if ((base_dev >> MULTI_FLAG_BITS) == 0) [[likely]]
            {
                compressed_device_addr[phys_addr - 1] = 0;
                continue;
            }
            const auto [more_entries, new_start] = impl->multi_dev_address.Unregister(static_cast<uint32_t>(start_page_d + i), base_dev & MULTI_MASK);
            // Each extra mapping increments the count, including the third and later views.
            if (VideoCommon::Coherence::Manager* cm =
                    coherence_manager.load(std::memory_order_acquire)) [[unlikely]] {
                cm->OnAliasReleased(phys_addr - 1U);
            }
            if (!more_entries)
            {
                compressed_device_addr[phys_addr - 1] = impl->multi_dev_address.ReleaseEntry(new_start);
                continue;
            }
            compressed_device_addr[phys_addr - 1] = new_start | MULTI_FLAG;
        }
    }
    if (num_pages != 0)
    {
        UpdateContinuityBoundary(start_page_d + num_pages);
    }
}

template <typename Traits>
std::vector<typename DeviceMemoryManager<Traits>::MappedRun> DeviceMemoryManager<Traits>::MappedRuns()
{
    std::vector<MappedRun> runs;
    ForEachMappedDeviceRange([&](DAddr start, uint64_t size) {
        for (DAddr address = start; address < start + size; address += DEVICE_PAGESIZE)
        {
            const auto [asid, virtual_address] = ExtractCPUBacking(address >> DEVICE_PAGEBITS);
            if (!runs.empty())
            {
                MappedRun& last = runs.back();
                if (last.asid == asid.id && last.address + last.size == address &&
                    last.virtual_address + last.size == virtual_address)
                {
                    last.size += DEVICE_PAGESIZE;
                    continue;
                }
            }
            runs.push_back({address, virtual_address, DEVICE_PAGESIZE, asid.id});
        }
    });
    return runs;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Serialize(Common::StateArchive& ar)
{
    std::vector<MappedRun> runs = MappedRuns();
    if (ar.IsLoading())
    {
        for (const MappedRun& run : runs)
        {
            Unmap(run.address, run.size);
        }
    }
    ar(*impl, runs);
    if (ar.IsLoading())
    {
        for (const MappedRun& run : runs)
        {
            const Asid asid{run.asid};
            if (run.address >= device_as_size || run.size > device_as_size - run.address ||
                GetRegisteredProcess(asid) == nullptr)
            {
                throw Common::StateError("The state is damaged: wrong device memory");
            }
            Map(run.address, run.virtual_address, run.size, asid);
        }
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::PrepareEngineWrite(DAddr addr, uint64_t size)
{
    const uint64_t page = addr >> page_bits;
    const bool within_one_page =
        size != 0 && addr < device_as_size && size <= page_size - (addr & page_mask);
    if (within_one_page && !HasAliases(page) && NeedsNoInPlacePreparation(page))
    {
        MarkEngineWritten(addr, size);
        return;
    }
    const auto prepare = [this](DAddr range_addr, uint64_t range_size) {
        MarkEngineWritten(range_addr, range_size);
        if (!InPlaceReadsEnabled())
        {
            return;
        }
        if (device_inter != nullptr)
        {
            device_inter->WaitInPlaceReads(range_addr, range_size);
        }
        ExcludeFromInPlace(range_addr, range_size);
    };
    ForRangeAndAliases(addr, size, prepare);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::MarkEngineWrittenAliases(DAddr addr, uint64_t size)
{
    ForRangeAndAliases(addr, size, [this](DAddr range_addr, uint64_t range_size) {
        MarkEngineWritten(range_addr, range_size);
    });
}

template <typename Traits>
template <typename Func>
void DeviceMemoryManager<Traits>::ForRangeAndAliases(DAddr addr, uint64_t size, Func&& func)
{
    func(addr, size);
    thread_local Common::ScratchBuffer<uint32_t> aliases;
    ForEachPage(addr, size, [&](uint64_t page) {
        if (!HasAliases(page)) [[likely]]
        {
            return;
        }
        const uint32_t physical = compressed_physical_ptr[page];
        const DAddr start = std::max<DAddr>(addr, page << page_bits);
        const uint64_t length = std::min<DAddr>(addr + size, (page + 1) << page_bits) - start;
        const uint64_t physical_addr = (static_cast<uint64_t>(physical - 1U) << page_bits) + (start & page_mask);
        ApplyOpOnPAddr(physical_addr, aliases, [&](DAddr alias) {
            if ((alias >> page_bits) != page)
            {
                func(alias, length);
            }
        });
    });
}

template <typename Traits>
uint8_t * DeviceMemoryManager<Traits>::GetSpan(const DAddr src_addr, const std::size_t size)
{
    size_t page_index = src_addr >> page_bits;
    size_t subbits = src_addr & page_mask;
    if (src_addr >= device_as_size || size > device_as_size - src_addr)
    {
        return nullptr;
    }
    if (size <= page_size - subbits)
    {
        return GetPointer<uint8_t>(src_addr);
    }
    const size_t end_page = ((src_addr + size - 1) >> page_bits) + 1;
    if (NextContinuityBoundary(page_index + 1, end_page) != end_page)
    {
        return nullptr;
    }
    return GetPointer<uint8_t>(src_addr);
}

template <typename Traits>
const uint8_t * DeviceMemoryManager<Traits>::GetSpan(const DAddr src_addr, const std::size_t size) const
{
    size_t page_index = src_addr >> page_bits;
    size_t subbits = src_addr & page_mask;
    if (src_addr >= device_as_size || size > device_as_size - src_addr)
    {
        return nullptr;
    }
    if (size <= page_size - subbits)
    {
        return GetPointer<uint8_t>(src_addr);
    }
    const size_t end_page = ((src_addr + size - 1) >> page_bits) + 1;
    if (NextContinuityBoundary(page_index + 1, end_page) != end_page)
    {
        return nullptr;
    }
    return GetPointer<uint8_t>(src_addr);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::InnerGatherDeviceAddresses(Common::ScratchBuffer<uint32_t>& buffer, uint64_t address)
{
    size_t phys_addr = address >> page_bits;
    std::scoped_lock lk(mapping_guard);
    uint32_t backing = compressed_device_addr[phys_addr];
    if ((backing >> MULTI_FLAG_BITS) != 0)
    {
        impl->multi_dev_address.GatherValues(backing & MULTI_MASK, buffer);
        return;
    }
    buffer.resize(1);
    buffer[0] = backing;
}

template <typename Traits>
template <typename T>
T * DeviceMemoryManager<Traits>::GetPointer(DAddr address)
{
    const size_t index = address >> DEVICE_PAGEBITS;
    const size_t offset = address & DEVICE_PAGEMASK;
    uint32_t phys_addr = compressed_physical_ptr[index];
    if (phys_addr == 0) [[unlikely]]
    {
        return nullptr;
    }
    return GetPointerFromRaw<T>((static_cast<uint64_t>(phys_addr - 1) << DEVICE_PAGEBITS) + offset);
}

template <typename Traits>
template <typename T>
const T * DeviceMemoryManager<Traits>::GetPointer(DAddr address) const
{
    const size_t index = address >> DEVICE_PAGEBITS;
    const size_t offset = address & DEVICE_PAGEMASK;
    uint32_t phys_addr = compressed_physical_ptr[index];
    if (phys_addr == 0) [[unlikely]] 
    {
        return nullptr;
    }
    return GetPointerFromRaw<T>((static_cast<uint64_t>(phys_addr - 1) << DEVICE_PAGEBITS) + offset);
}

template <typename Traits>
template <typename T>
void DeviceMemoryManager<Traits>::Write(DAddr address, T value)
{
    MarkEngineWrittenAliases(address, sizeof(T));
    T* ptr = GetPointer<T>(address);
    if (!ptr) [[unlikely]] 
    {
        return;
    }
    std::memcpy(ptr, &value, sizeof(T));
}

template <typename Traits>
template <typename T>
T DeviceMemoryManager<Traits>::Read(DAddr address) const
{
    const T* ptr = GetPointer<T>(address);
    T result{};
    if (!ptr) [[unlikely]]
    {
        return result;
    }
    std::memcpy(&result, ptr, sizeof(T));
    return result;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WalkBlock(DAddr addr, std::size_t size, auto on_unmapped, auto on_memory, auto increment)
{
    std::size_t remaining_size = size;
    std::size_t page_index = addr >> DEVICE_PAGEBITS;
    std::size_t page_offset = addr & DEVICE_PAGEMASK;
    const size_t end_page = (addr + size + DEVICE_PAGEMASK) >> DEVICE_PAGEBITS;

    while (remaining_size)
    {
        const size_t next_pages = NextContinuityBoundary(page_index + 1, end_page) - page_index;
        const std::size_t copy_amount = std::min((next_pages << DEVICE_PAGEBITS) - page_offset, remaining_size);
        const uint64_t current_vaddr = static_cast<uint64_t>((page_index << DEVICE_PAGEBITS) + page_offset);
        SCOPE_EXIT{
            page_index += next_pages;
            page_offset = 0;
            increment(copy_amount);
            remaining_size -= copy_amount;
        };

        uint32_t phys_addr = compressed_physical_ptr[page_index];
        if (phys_addr == 0)
        {
            on_unmapped(copy_amount, current_vaddr);
            continue;
        }
        uint8_t * mem_ptr = GetPointerFromRaw<uint8_t>((static_cast<uint64_t>(phys_addr - 1) << DEVICE_PAGEBITS) + page_offset);
        on_memory(copy_amount, mem_ptr);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::ReadBlock(DAddr address, void * dest_pointer, size_t size)
{
    device_inter->FlushRegion(address, size);
    WalkBlock(address, size, [&](size_t copy_amount, DAddr current_vaddr)
        {
            if (const uint64_t count = CountUnmapped(unmapped_reads); count != 0) {
                LOG_ERROR(HW_Memory, "Unmapped Device ReadBlock @ 0x{:016X} (start address = 0x{:016X}, size = {}, occurrences = {})", current_vaddr, address, size, count);
            }
            std::memset(dest_pointer, 0, copy_amount);
        },
        [&](size_t copy_amount, const uint8_t* const src_ptr)
        {
            std::memcpy(dest_pointer, src_ptr, copy_amount);
        },
        [&](const std::size_t copy_amount)
        {
            dest_pointer = static_cast<uint8_t*>(dest_pointer) + copy_amount;
        });
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WriteBlock(DAddr address, const void* src_pointer, size_t size)
{
    MarkEngineWrittenAliases(address, size);
    WalkBlock(address, size, [&](size_t copy_amount, DAddr current_vaddr) 
        {
            LOG_ERROR(HW_Memory, "Unmapped Device WriteBlock @ 0x{:016X} (start address = 0x{:016X}, size = {})", current_vaddr, address, size);
        },
        [&](size_t copy_amount, uint8_t* const dst_ptr)
        {
            std::memcpy(dst_ptr, src_pointer, copy_amount);
        },
        [&](const std::size_t copy_amount)
        {
            src_pointer = static_cast<const uint8_t*>(src_pointer) + copy_amount;
        });
    device_inter->InvalidateRegion(address, size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::GpuWrittenResults(DAddr address, size_t size,
                                                    std::vector<std::pair<DAddr, uint64_t>>& ranges)
{
    if (device_inter) {
        device_inter->GpuWrittenResults(address, size, ranges);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::ReadBlockUnsafe(DAddr address, void* dest_pointer, size_t size)
{
    WalkBlock(address, size,[&](size_t copy_amount, DAddr current_vaddr) 
        {
            if (const uint64_t count = CountUnmapped(unmapped_reads); count != 0) {
                LOG_ERROR(HW_Memory, "Unmapped Device ReadBlock @ 0x{:016X} (start address = 0x{:016X}, size = {}, occurrences = {})", current_vaddr, address, size, count);
            }
            std::memset(dest_pointer, 0, copy_amount);
        },
        [&](size_t copy_amount, const uint8_t* const src_ptr)
        {
            std::memcpy(dest_pointer, src_ptr, copy_amount);
        },
        [&](const std::size_t copy_amount)
        {
            dest_pointer = static_cast<uint8_t*>(dest_pointer) + copy_amount;
        });
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WriteBlockUnsafe(DAddr address, const void* src_pointer, size_t size)
{
    MarkEngineWrittenAliases(address, size);
    WalkBlock(address, size, [&](size_t copy_amount, DAddr current_vaddr)
        {
            LOG_ERROR(HW_Memory,"Unmapped Device WriteBlock @ 0x{:016X} (start address = 0x{:016X}, size = {})", current_vaddr, address, size);
        },
        [&](size_t copy_amount, uint8_t* const dst_ptr)
        {
            std::memcpy(dst_ptr, src_pointer, copy_amount);
        },
        [&](const std::size_t copy_amount)
        {
            src_pointer = static_cast<const uint8_t*>(src_pointer) + copy_amount;
        });
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WriteBlockForGpuReadback(DAddr address,
                                                         const void* src_pointer, size_t size)
{
    MarkEngineWrittenAliases(address, size);
    const bool coalesce = size >= 96 * 1024 * 1024;
    Common::CoalescedMemoryCopy copies;
#if defined(__APPLE__)
    // A process can hold CPU stores to these pages the caches do not know yet; it merges them.
    DAddr cursor = address;
    IMemory* memory = nullptr;
    size_t memory_asid = std::numeric_limits<size_t>::max();
    const auto copy_changed = [](uint8_t* dst, const uint8_t* src, uint64_t bytes, void*) {
        Common::CopyChangedMemoryForReadback(dst, src, bytes);
    };
    // Retirement holds the cache mutex and excludes cancelled CPU writes.
    WalkBlock(address, size, [&](size_t, DAddr current_vaddr)
        {
            copies.Flush();
            if (const uint64_t count = CountUnmapped(unmapped_writes); count != 0) {
                LOG_ERROR(HW_Memory, "Unmapped Device WriteBlock @ 0x{:016X} (start address = 0x{:016X}, size = {}, occurrences = {})", current_vaddr, address, size, count);
            }
        },
        [&](size_t copy_amount, uint8_t* const dst_ptr)
        {
            const uint8_t* const src = static_cast<const uint8_t*>(src_pointer);
            for (size_t done = 0; done < copy_amount;)
            {
                const DAddr at = cursor + done;
                const auto [asid, backing] = ExtractCPUBacking(at >> DEVICE_PAGEBITS);
                const uint64_t base = Common::AlignDown(backing, DEVICE_PAGESIZE);
                size_t run = std::min<size_t>(DEVICE_PAGESIZE - (at & DEVICE_PAGEMASK), copy_amount - done);
                // Merge the following pages while their CPU backing stays contiguous
                while (backing != 0 && done + run < copy_amount)
                {
                    const auto [next_asid, next_backing] = ExtractCPUBacking((at + run) >> DEVICE_PAGEBITS);
                    if (next_asid.id != asid.id ||
                        Common::AlignDown(next_backing, DEVICE_PAGESIZE) != base + (at & DEVICE_PAGEMASK) + run)
                        break;
                    run += std::min<size_t>(DEVICE_PAGESIZE, copy_amount - done - run);
                }
                if (backing != 0 && asid.id != memory_asid)
                {
                    memory = GetRegisteredProcess(asid);
                    memory_asid = asid.id;
                }
                if (backing == 0 || memory == nullptr ||
                    !memory->WriteGpuReadback(base + (at & DEVICE_PAGEMASK), dst_ptr + done,
                                              src + done, run, copy_changed, nullptr))
                {
                    if (coalesce) copies.Append(dst_ptr + done, src + done, run);
                    else Common::CopyChangedMemoryForReadback(dst_ptr + done, src + done, run);
                }
                done += run;
            }
        },
        [&](const std::size_t copy_amount)
        {
            src_pointer = static_cast<const uint8_t*>(src_pointer) + copy_amount;
            cursor += copy_amount;
        });
#else
    // Non-Apple platforms do not hold deferred NCE CPU stores in guest RAM; avoid walking
    // CPU backing pages or calling Memory::WriteGpuReadback (which always returns false).
    WalkBlock(address, size, [&](size_t, DAddr current_vaddr)
        {
            copies.Flush();
            if (const uint64_t count = CountUnmapped(unmapped_writes); count != 0) {
                LOG_ERROR(HW_Memory, "Unmapped Device WriteBlock @ 0x{:016X} (start address = 0x{:016X}, size = {}, occurrences = {})", current_vaddr, address, size, count);
            }
        },
        [&](size_t copy_amount, uint8_t* const dst_ptr)
        {
            const uint8_t* const src = static_cast<const uint8_t*>(src_pointer);
            if (coalesce) copies.Append(dst_ptr, src, copy_amount);
            else Common::CopyChangedMemoryForReadback(dst_ptr, src, copy_amount);
        },
        [&](const std::size_t copy_amount)
        {
            src_pointer = static_cast<const uint8_t*>(src_pointer) + copy_amount;
        });
#endif
    copies.Flush();
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::TryRunInPlaceGpuReadback(DAddr address, size_t size,
                                                           void (*fn)(uint8_t*, uint64_t, void*),
                                                           void* user)
{
    if (size == 0) return true;
    if (address >= device_as_size || size > device_as_size - address) return false;
    // Fast path requires a single contiguous physical/CPU-backed range owned by at most
    // one registered process. Any fragmented or multi-process range falls back safely.
    const size_t first_page = address >> DEVICE_PAGEBITS;
    const size_t last_page = (address + size - 1) >> DEVICE_PAGEBITS;
    if (NextContinuityBoundary(first_page + 1, last_page + 1) != last_page + 1) return false;
    uint8_t* const dst_ptr = GetPointer<uint8_t>(address);
    if (dst_ptr == nullptr) return false;
    const uintptr_t expected_host_base = reinterpret_cast<uintptr_t>(dst_ptr);
#if defined(__APPLE__)
    const auto [asid0, backing0] = ExtractCPUBacking(first_page);
    const uint64_t vaddr_base = Common::AlignDown(backing0, DEVICE_PAGESIZE) + (address & DEVICE_PAGEMASK);
    for (size_t page = first_page + 1; page <= last_page; ++page)
    {
        const DAddr page_addr = static_cast<DAddr>(page) << DEVICE_PAGEBITS;
        uint8_t* const ptr = GetPointer<uint8_t>(page_addr);
        if (reinterpret_cast<uintptr_t>(ptr) != expected_host_base + (page_addr - address))
        {
            return false;
        }
        const auto [asid, backing] = ExtractCPUBacking(page);
        if (backing0 == 0)
        {
            if (backing != 0) return false;
        }
        else
        {
            if (backing == 0 || asid.id != asid0.id ||
                Common::AlignDown(backing, DEVICE_PAGESIZE) !=
                    Common::AlignDown(backing0, DEVICE_PAGESIZE) + ((page - first_page) << DEVICE_PAGEBITS))
            {
                return false;
            }
        }
    }
    if (backing0 == 0)
    {
        MarkEngineWrittenAliases(address, size);
        fn(dst_ptr, size, user);
        return true;
    }
    IMemory* const memory = GetRegisteredProcess(asid0);
    if (memory == nullptr)
    {
        MarkEngineWrittenAliases(address, size);
        fn(dst_ptr, size, user);
        return true;
    }
    struct RunCtx
    {
        DeviceMemoryManager* self;
        DAddr address;
        size_t size;
        void (*fn)(uint8_t*, uint64_t, void*);
        void* user;
    };
    RunCtx run_ctx{this, address, size, fn, user};
    const auto run_cb = [](uint8_t* dst, uint64_t bytes, void* ctx_ptr) {
        const RunCtx& c = *static_cast<const RunCtx*>(ctx_ptr);
        c.self->MarkEngineWrittenAliases(c.address, c.size);
        c.fn(dst, bytes, c.user);
    };
    return memory->TryRunInPlaceGpuReadback(vaddr_base, dst_ptr, size, run_cb, &run_ctx);
#else
    for (size_t page = first_page + 1; page <= last_page; ++page)
    {
        const DAddr page_addr = static_cast<DAddr>(page) << DEVICE_PAGEBITS;
        uint8_t* const ptr = GetPointer<uint8_t>(page_addr);
        if (reinterpret_cast<uintptr_t>(ptr) != expected_host_base + (page_addr - address))
        {
            return false;
        }
    }
    MarkEngineWrittenAliases(address, size);
    fn(dst_ptr, size, user);
    return true;
#endif
}

template <typename Traits>
Asid DeviceMemoryManager<Traits>::RegisterProcess(IMemory * memory_device_inter)
{
    std::scoped_lock lk(process_guard);
    size_t new_id{};
    if (!id_pool.empty())
    {
        new_id = id_pool.front();
        id_pool.pop_front();
        registered_processes[new_id] = memory_device_inter;
    }
    else
    {
        registered_processes.emplace_back(memory_device_inter);
        new_id = registered_processes.size() - 1U;
    }
    return Asid{new_id};
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::ProtectsReadCachedPages()
{
    std::scoped_lock lk(process_guard);
    bool any = false;
    for (IMemory* memory : registered_processes)
    {
        if (memory == nullptr) continue;
        if (!memory->ProtectsReadCachedRegions()) return false;
        any = true;
    }
    return any;
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::ProtectsQueryResults()
{
    std::scoped_lock lk(process_guard);
    bool any = false;
    for (IMemory* memory : registered_processes)
    {
        if (memory == nullptr) continue;
        if (!memory->ProtectsQueryResults()) return false;
        any = true;
    }
    return any;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UnregisterProcess(Asid asid)
{
    std::scoped_lock lk(process_guard);
    registered_processes[asid.id] = nullptr;
    id_pool.push_front(asid.id);
}

template <typename Traits>
IMemory* DeviceMemoryManager<Traits>::GetRegisteredProcess(Asid asid)
{
    // A session's last allocation can be released on the compositor/GPU thread.
    // Protect the registry and recycled IDs against concurrent registration.
    std::scoped_lock lk(process_guard);
    return asid.id < registered_processes.size() ? registered_processes[asid.id] : nullptr;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::RegisterNativeRead(DAddr addr, size_t size)
{
#if defined(__APPLE__)
    static const bool enabled = std::getenv("NXEMU_NCE_PRECISE_READ_TRACKING") != nullptr;
    if (!enabled || size == 0) return;
    Common::ScopedRangeLock lk(counter_guard, addr, size);
    const size_t end = Common::DivCeil(addr + size, DEVICE_PAGESIZE);
    IMemory* run_memory = nullptr;
    Asid run_asid{};
    uint64_t run_begin{};
    size_t run_bytes{};
    const auto flush_run = [&] {
        if (run_bytes != 0 && run_memory != nullptr)
        {
            run_memory->RasterizerSetNativeReadAccess(run_begin, run_bytes, true);
        }
        run_bytes = 0;
    };
    {
        std::scoped_lock set_lock{native_read_pages_mutex};
        for (size_t page = addr >> DEVICE_PAGEBITS; page < end; ++page)
        {
            const auto [asid, address] = ExtractCPUBacking(page);
            if (address == 0) continue;
            native_read_pages.insert(page);
            has_native_read_pages.store(true, std::memory_order_release);
        }
    }
    for (size_t page = addr >> DEVICE_PAGEBITS; page < end; ++page)
    {
        const auto [asid, address] = ExtractCPUBacking(page);
        if (address == 0)
        {
            flush_run();
            continue;
        }
        const uint64_t page_vaddr = Common::AlignDown(address, DEVICE_PAGESIZE);
        if (run_bytes != 0 && asid.id == run_asid.id && page_vaddr == run_begin + run_bytes)
        {
            run_bytes += DEVICE_PAGESIZE;
            continue;
        }
        flush_run();
        run_memory = GetRegisteredProcess(asid);
        if (run_memory != nullptr)
        {
            run_asid = asid;
            run_begin = page_vaddr;
            run_bytes = DEVICE_PAGESIZE;
        }
    }
    flush_run();
#endif
}

template <typename Traits>
void DeviceMemoryManager<Traits>::InvalidateNativeReadRegion(DAddr addr, size_t size)
{
#if defined(__APPLE__)
    // The common case performs no range walk, mapping lookup or protection change.
    if (size == 0 || !has_native_read_pages.load(std::memory_order_acquire)) return;
    const size_t begin = addr >> DEVICE_PAGEBITS;
    const size_t end = Common::DivCeil(addr + size, DEVICE_PAGESIZE);
    std::vector<size_t> pages;
    {
        std::scoped_lock set_lock{native_read_pages_mutex};
        std::set<size_t>::iterator it = native_read_pages.lower_bound(begin);
        if (it == native_read_pages.end() || *it >= end) return;
        while (it != native_read_pages.end() && *it < end)
        {
            pages.push_back(*it);
            it = native_read_pages.erase(it);
        }
        if (native_read_pages.empty())
        {
            has_native_read_pages.store(false, std::memory_order_release);
        }
    }
    Common::ScopedRangeLock lk(counter_guard, addr, size);
    IMemory* run_memory = nullptr;
    Asid run_asid{};
    uint64_t run_begin{};
    size_t run_bytes{};
    const auto flush_run = [&] {
        if (run_bytes != 0 && run_memory != nullptr)
        {
            run_memory->RasterizerSetNativeReadAccess(run_begin, run_bytes, false);
        }
        run_bytes = 0;
    };
    for (const size_t page : pages)
    {
        const auto [asid, address] = ExtractCPUBacking(page);
        if (address == 0)
        {
            flush_run();
            continue;
        }
        const uint64_t page_vaddr = Common::AlignDown(address, DEVICE_PAGESIZE);
        if (run_bytes != 0 && asid.id == run_asid.id && page_vaddr == run_begin + run_bytes)
        {
            run_bytes += DEVICE_PAGESIZE;
            continue;
        }
        flush_run();
        run_memory = GetRegisteredProcess(asid);
        if (run_memory != nullptr)
        {
            run_asid = asid;
            run_begin = page_vaddr;
            run_bytes = DEVICE_PAGESIZE;
        }
    }
    flush_run();
#endif
}

template <typename Traits>
void DeviceMemoryManager<Traits>::DetachReadCachedHolds(DAddr address, size_t size)
{
    const size_t page_end = Common::DivCeil(address + size, DEVICE_PAGESIZE);
    for (size_t page = address >> DEVICE_PAGEBITS; page < page_end; ++page)
    {
        CounterAtomicType& counter = read_cached_pages->at(page >> subentries_shift).Count(page);
        if (counter.load(std::memory_order_acquire) == 0) [[likely]]
        {
            continue;
        }
        const CounterType held = counter.exchange(0, std::memory_order_acq_rel);
        if (held == 0)
        {
            continue;
        }
        const int32_t release = -static_cast<int32_t>(held);
        ForEachProcessRange(static_cast<DAddr>(page) << DEVICE_PAGEBITS, DEVICE_PAGESIZE,
                            [release](IMemory& memory, uint64_t begin, uint64_t bytes) {
            memory.UpdateGuestPageWatch(begin, bytes, GuestPageWatch::ReadCached, release);
        });
        std::scoped_lock lk{detached_holds_mutex};
        detached_read_cached_holds[page] += held;
        has_detached_holds.store(true, std::memory_order_release);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::MoveCachedWatches(DAddr address, size_t size, bool caching)
{
#if !defined(__APPLE__)
    const size_t page_end = Common::DivCeil(address + size, DEVICE_PAGESIZE);
    IMemory* run_memory = nullptr;
    Asid run_asid{};
    uint64_t run_begin{};
    size_t run_bytes{};
    const auto flush_run = [&] {
        if (run_bytes != 0 && run_memory != nullptr)
        {
            DeviceMethods::MarkRegionCaching(run_memory, run_begin, run_bytes, caching);
        }
        run_bytes = 0;
    };
    for (size_t page = address >> DEVICE_PAGEBITS; page < page_end; ++page)
    {
        const auto [asid, backing] = ExtractCPUBacking(page);
        if (backing == 0 ||
            cached_pages->at(page >> subentries_shift).Count(page).load(std::memory_order_acquire) == 0)
        {
            flush_run();
            continue;
        }
        const uint64_t page_vaddr = Common::AlignDown(backing, DEVICE_PAGESIZE);
        if (run_bytes != 0 && asid.id == run_asid.id && page_vaddr == run_begin + run_bytes)
        {
            run_bytes += DEVICE_PAGESIZE;
            continue;
        }
        flush_run();
        run_memory = GetRegisteredProcess(asid);
        run_asid = asid;
        run_begin = page_vaddr;
        run_bytes = DEVICE_PAGESIZE;
    }
    flush_run();
#endif
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::ReleaseDetachedHolds(DAddr addr, size_t size, int32_t delta)
{
    const size_t page_begin = addr >> DEVICE_PAGEBITS;
    const size_t page_end = Common::DivCeil(addr + size, DEVICE_PAGESIZE);
    std::scoped_lock lk{detached_holds_mutex};
    bool detached = false;
    for (size_t page = page_begin; page < page_end && !detached; ++page)
    {
        detached = detached_read_cached_holds.contains(page);
    }
    if (!detached)
    {
        return false;
    }
    for (size_t page = page_begin; page < page_end; ++page)
    {
        const std::unordered_map<size_t, int32_t>::iterator it = detached_read_cached_holds.find(page);
        if (it != detached_read_cached_holds.end())
        {
            // Released when its backing changed
            it->second += delta;
            if (it->second <= 0)
            {
                detached_read_cached_holds.erase(it);
            }
            continue;
        }
        const DAddr page_addr = static_cast<DAddr>(page) << DEVICE_PAGEBITS;
        const DAddr begin = std::max<DAddr>(addr, page_addr);
        const DAddr end = std::min<DAddr>(addr + size, page_addr + DEVICE_PAGESIZE);
        read_cached_pages->at(page >> subentries_shift).Count(page).fetch_add(static_cast<CounterType>(delta), std::memory_order_release);
        ForEachProcessRange(begin, end - begin, [delta](IMemory& memory, uint64_t range_begin, uint64_t bytes) {
            memory.UpdateGuestPageWatch(range_begin, bytes, GuestPageWatch::ReadCached, delta);
        });
    }
    if (detached_read_cached_holds.empty())
    {
        has_detached_holds.store(false, std::memory_order_release);
    }
    return true;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesReadCachedCountLocked(DAddr addr, size_t size,
                                                                  int32_t delta)
{
    if (delta < 0 && has_detached_holds.load(std::memory_order_acquire) &&
        ReleaseDetachedHolds(addr, size, delta))
    {
        return;
    }
    const size_t page_end = Common::DivCeil(addr + size, DEVICE_PAGESIZE);
    for (size_t page = addr >> DEVICE_PAGEBITS; page < page_end; ++page)
    {
        read_cached_pages->at(page >> subentries_shift).Count(page).fetch_add(static_cast<CounterType>(delta), std::memory_order_release);
    }
    ForEachProcessRange(addr, size, [delta](IMemory& memory, uint64_t begin, uint64_t bytes) {
        memory.UpdateGuestPageWatch(begin, bytes, GuestPageWatch::ReadCached, delta);
    });
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesWriteProtectedCount(DAddr addr, uint64_t size, int32_t delta)
{
    ForEachProcessRange(addr, size, [delta](IMemory& memory, uint64_t begin, uint64_t bytes) {
        memory.UpdateGuestPageWatch(begin, bytes, GuestPageWatch::WriteProtected, delta);
    });
}

template <typename Traits>
template <typename Func>
void DeviceMemoryManager<Traits>::ForEachProcessRange(DAddr addr, uint64_t size, Func&& func)
{
    if (size == 0) return;
    Common::ScopedRangeLock lk(counter_guard, addr, size);
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t page_end = Common::DivCeil(addr + size, DEVICE_PAGESIZE);
    uint64_t page = addr >> DEVICE_PAGEBITS;
    IMemory* memory = nullptr;
    Asid current_asid{};
    uint64_t begin{};
    uint64_t bytes{};
    const auto flush = [&] {
        if (bytes && memory) func(*memory, begin, bytes);
        bytes = 0;
    };
    for (; page < page_end; ++page)
    {
        const auto [asid, address] = ExtractCPUBacking(page);
        if (address == 0)
        {
            flush();
            continue;
        }
        const uint64_t base = Common::AlignDown(address, DEVICE_PAGESIZE);
        if (!bytes || asid.id != current_asid.id || base != begin + bytes)
        {
            flush();
            current_asid = asid;
            memory = GetRegisteredProcess(asid);
            begin = base;
        }
        bytes += DEVICE_PAGESIZE;
    }
    flush();
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesCachedCount(DAddr addr, size_t size, int32_t delta)
{
    Common::ScopedRangeLock lk(counter_guard, addr, size);
    uint64_t uncache_begin = 0;
    uint64_t cache_begin = 0;
    uint64_t uncache_bytes = 0;
    uint64_t cache_bytes = 0;

    std::atomic_thread_fence(std::memory_order_acquire);
    const size_t page_end = Common::DivCeil(addr + size, DEVICE_PAGESIZE);
    size_t page = addr >> DEVICE_PAGEBITS;
    auto [asid, base_vaddress] = ExtractCPUBacking(page);
    IMemory* memory_device_inter = GetRegisteredProcess(asid);
    const auto release_pending = [&]
    {
        if (uncache_bytes > 0)
        {
            if (memory_device_inter != nullptr)
            {
                DeviceMethods::MarkRegionCaching(memory_device_inter, uncache_begin << DEVICE_PAGEBITS, uncache_bytes, false);
            }
            uncache_bytes = 0;
        }
        if (cache_bytes > 0)
        {
            if (memory_device_inter != nullptr)
            {
                DeviceMethods::MarkRegionCaching(memory_device_inter, cache_begin << DEVICE_PAGEBITS, cache_bytes, true);
            }
            cache_bytes = 0;
        }
    };
    size_t old_vpage = (base_vaddress >> DEVICE_PAGEBITS) - 1;
    for (; page != page_end; ++page)
    {
        CounterAtomicType& count = cached_pages->at(page >> subentries_shift).Count(page);
        auto [asid_2, vpage] = ExtractCPUBacking(page);
        vpage >>= DEVICE_PAGEBITS;

        if (vpage == 0) [[unlikely]]
        {
            // Keep counting pages without a backing, they are balanced once the page is mapped
            count.fetch_add(static_cast<CounterType>(delta), std::memory_order_release);
            release_pending();
            continue;
        }

        if (asid.id != asid_2.id) [[unlikely]]
        {
            release_pending();
            memory_device_inter = GetRegisteredProcess(asid_2);
            asid = asid_2;
        }

        if (vpage != old_vpage + 1) [[unlikely]]
        {
            release_pending();
        }

        old_vpage = vpage;

        // Adds or subtracts 1, as count is a unsigned 8-bit value
        count.fetch_add(static_cast<CounterType>(delta), std::memory_order_release);

        // Assume delta is either -1 or 1
        if (count.load(std::memory_order::relaxed) == 0)
        {
            if (uncache_bytes == 0)
            {
                uncache_begin = vpage;
            }
            uncache_bytes += DEVICE_PAGESIZE;
        }
        else if (uncache_bytes > 0)
        {
            DeviceMethods::MarkRegionCaching(memory_device_inter, uncache_begin << DEVICE_PAGEBITS, uncache_bytes, false);
            uncache_bytes = 0;
        }
        if (count.load(std::memory_order::relaxed) == 1 && delta > 0)
        {
            if (cache_bytes == 0)
            {
                cache_begin = vpage;
            }
            cache_bytes += DEVICE_PAGESIZE;
        }
        else if (cache_bytes > 0)
        {
            DeviceMethods::MarkRegionCaching(memory_device_inter, cache_begin << DEVICE_PAGEBITS, cache_bytes, true);
            cache_bytes = 0;
        }
    }
    release_pending();
}
} // namespace Core

namespace Tegra
{
struct MaxwellDeviceMethods
{
    static inline void MarkRegionCaching(IMemory * interface, uint64_t address, size_t size, bool caching)
    {
        interface->UpdateGuestPageWatch(address, size, GuestPageWatch::Cached, caching ? 1 : -1);
    }
};
} // namespace Tegra

template struct Core::DeviceMemoryManagerAllocator<Tegra::MaxwellDeviceTraits>;
template class Core::DeviceMemoryManager<Tegra::MaxwellDeviceTraits>;

template const uint8_t* Tegra::MaxwellDeviceMemoryManager::GetPointer<uint8_t>(DAddr addr) const;
template uint8_t* Tegra::MaxwellDeviceMemoryManager::GetPointer<uint8_t>(DAddr addr);

template uint8_t Tegra::MaxwellDeviceMemoryManager::Read<uint8_t>(DAddr addr) const;
template uint16_t Tegra::MaxwellDeviceMemoryManager::Read<uint16_t>(DAddr addr) const;
template uint32_t Tegra::MaxwellDeviceMemoryManager::Read<uint32_t>(DAddr addr) const;
template uint64_t Tegra::MaxwellDeviceMemoryManager::Read<uint64_t>(DAddr addr) const;
template void Tegra::MaxwellDeviceMemoryManager::Write<uint8_t>(DAddr addr, uint8_t data);
template void Tegra::MaxwellDeviceMemoryManager::Write<uint16_t>(DAddr addr, uint16_t data);
template void Tegra::MaxwellDeviceMemoryManager::Write<uint32_t>(DAddr addr, uint32_t data);
template void Tegra::MaxwellDeviceMemoryManager::Write<uint64_t>(DAddr addr, uint64_t data);
