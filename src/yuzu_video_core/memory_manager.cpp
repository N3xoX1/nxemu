// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include "common/alignment.h"
#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/guest_memory.h"
#include "yuzu_video_core/continuous_range_cache.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/invalidation_accumulator.h"
#include "yuzu_video_core/coherence/physical_dependencies.h"
#include "yuzu_video_core/mapping_changes.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/renderer_base.h"

namespace Tegra {

std::atomic<size_t> MemoryManager::unique_identifier_generator{};

MemoryManager::MemoryManager(MaxwellDeviceMemoryManager& memory_, uint64_t address_space_bits_, GPUVAddr split_address_, uint64_t big_page_bits_, uint64_t page_bits_) : 
    memory{memory_}, 
    address_space_bits{address_space_bits_},
    split_address{split_address_},
    page_bits{page_bits_},
    big_page_bits{big_page_bits_},
    entries{},
    big_entries{},
    page_table{address_space_bits, address_space_bits + page_bits - 38, page_bits != big_page_bits ? page_bits : 0},
    kind_map{PTEKind::INVALID},
    unique_identifier{unique_identifier_generator.fetch_add(1, std::memory_order_acq_rel)},
    accumulator{std::make_unique<VideoCommon::InvalidationAccumulator>()}
{
    address_space_size = 1ULL << address_space_bits;
    page_size = 1ULL << page_bits;
    page_mask = page_size - 1ULL;
    big_page_size = 1ULL << big_page_bits;
    big_page_mask = big_page_size - 1ULL;
    const uint64_t page_table_bits = address_space_bits - page_bits;
    const uint64_t big_page_table_bits = address_space_bits - big_page_bits;
    const uint64_t page_table_size = 1ULL << page_table_bits;
    const uint64_t big_page_table_size = 1ULL << big_page_table_bits;
    page_table_mask = page_table_size - 1;
    big_page_table_mask = big_page_table_size - 1;

    big_entries.resize_lazy(big_page_table_size / 32);
    big_page_table_dev.resize_lazy(big_page_table_size);
    big_page_continuous.resize_lazy(big_page_table_size / continuous_bits);
    entries.resize_lazy(page_table_size / 32);
}

MemoryManager::MemoryManager(Tegra::Host1x::Host1x & host1x, uint64_t address_space_bits_, GPUVAddr split_address_, uint64_t big_page_bits_, uint64_t page_bits_) :
    MemoryManager(host1x.MemoryManager(), address_space_bits_, split_address_, big_page_bits_, page_bits_)
{
}

MemoryManager::~MemoryManager() = default;

template <bool is_big_page>
MemoryManager::EntryType MemoryManager::GetEntry(size_t position) const
{
    if constexpr (is_big_page)
    {
        position = position >> big_page_bits;
        const uint64_t entry_mask = big_entries[position / 32];
        const size_t sub_index = position % 32;
        return static_cast<EntryType>((entry_mask >> (2 * sub_index)) & 0x03ULL);
    }
    else
    {
        position = position >> page_bits;
        const uint64_t entry_mask = entries[position / 32];
        const size_t sub_index = position % 32;
        return static_cast<EntryType>((entry_mask >> (2 * sub_index)) & 0x03ULL);
    }
}

template <bool is_big_page>
void MemoryManager::SetEntry(size_t position, MemoryManager::EntryType entry)
{
    if constexpr (is_big_page)
    {
        position = position >> big_page_bits;
        const uint64_t entry_mask = big_entries[position / 32];
        const size_t sub_index = position % 32;
        big_entries[position / 32] =
            (~(3ULL << sub_index * 2) & entry_mask) | (static_cast<uint64_t>(entry) << sub_index * 2);
    }
    else
    {
        position = position >> page_bits;
        const uint64_t entry_mask = entries[position / 32];
        const size_t sub_index = position % 32;
        entries[position / 32] =
            (~(3ULL << sub_index * 2) & entry_mask) | (static_cast<uint64_t>(entry) << sub_index * 2);
    }
}

PTEKind MemoryManager::GetPageKind(GPUVAddr gpu_addr) const
{
    std::unique_lock lock(guard);
    return kind_map.GetValueAt(gpu_addr);
}

inline bool MemoryManager::IsBigPageContinuous(size_t big_page_index) const
{
    const uint64_t entry_mask = big_page_continuous[big_page_index / continuous_bits];
    const size_t sub_index = big_page_index % continuous_bits;
    return ((entry_mask >> sub_index) & 0x1ULL) != 0;
}

bool MemoryManager::IsHostContinuous(DAddr dev_addr) const
{
    uintptr_t base_ptr{reinterpret_cast<uintptr_t>(memory.GetPointer<uint8_t>(dev_addr))};
    if (base_ptr == 0)
    {
        return false;
    }
    for (DAddr page = dev_addr + page_size; page < dev_addr + big_page_size; page += page_size)
    {
        base_ptr += page_size;
        const uintptr_t next_ptr = reinterpret_cast<uintptr_t>(memory.GetPointer<uint8_t>(page));
        if (next_ptr == 0 || base_ptr != next_ptr)
        {
            return false;
        }
    }
    return true;
}

inline void MemoryManager::SetBigPageContinuous(size_t big_page_index, bool value)
{
    const uint64_t continuous_mask = big_page_continuous[big_page_index / continuous_bits];
    const size_t sub_index = big_page_index % continuous_bits;
    big_page_continuous[big_page_index / continuous_bits] =
        (~(1ULL << sub_index) & continuous_mask) | (value ? 1ULL << sub_index : 0);
}

void MemoryManager::NotifyMappingChanged(GPUVAddr gpu_addr, DAddr dev_addr, size_t size,
                                         EntryType entry_type, PTEKind kind, bool is_big_pages)
{
    boost::container::small_vector<std::pair<GPUVAddr, size_t>, 4> changed_ranges;
    GPUVAddr changed_addr{};
    size_t changed_size{};
    const auto finish_changed_range = [&] {
        if (changed_size != 0) {
            changed_ranges.emplace_back(changed_addr, changed_size);
            changed_size = 0;
        }
    };
    for (uint64_t offset{}; offset < size;) {
        const GPUVAddr current_gpu_addr = gpu_addr + offset;
        const EntryType big_entry = GetEntry<true>(current_gpu_addr);
        const bool has_small_pages = big_entry == EntryType::Free ||
                                     big_entry == EntryType::SmallPages;
        const bool use_big_page = is_big_pages && !has_small_pages;
        const EntryType old_entry = has_small_pages
                                   ? GetEntry<false>(current_gpu_addr)
                                   : big_entry;
        const size_t range_size = use_big_page ? big_page_size : page_size;
        bool mapping_changed = old_entry != entry_type;
        if (entry_type == EntryType::Mapped && old_entry == EntryType::Mapped) {
            mapping_changed = GpuToCpuAddress(current_gpu_addr) != dev_addr + offset;
            if (!mapping_changed && GetPageKind(current_gpu_addr) != kind) {
                // Preserve GPU writes using the old layout before invalidating a change of kind.
                rasterizer->ModifyGPUMemory(unique_identifier, gpu_addr, size, true);
                return;
            }
        }
        if (mapping_changed) {
            if (changed_size == 0) {
                changed_addr = current_gpu_addr;
            }
            changed_size += range_size;
        } else {
            finish_changed_range();
        }
        offset += range_size;
    }
    finish_changed_range();

    // All notifications precede any PTE changes, including big/small page conversions.
    for (const auto& [changed_gpu_addr, range_size] : changed_ranges) {
        rasterizer->ModifyGPUMemory(unique_identifier, changed_gpu_addr, range_size);
    }
}

template <MemoryManager::EntryType entry_type>
GPUVAddr MemoryManager::PageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size,
                                    PTEKind kind)
{
    if constexpr (entry_type == EntryType::Mapped) {
        page_table.ReserveRange(gpu_addr, size);
    }
    for (uint64_t offset{}; offset < size; offset += page_size) {
        const GPUVAddr current_gpu_addr = gpu_addr + offset;
        SetEntry<false>(current_gpu_addr, entry_type);
        if constexpr (entry_type == EntryType::Mapped) {
            const std::size_t index = PageEntryIndex<false>(current_gpu_addr);
            page_table[index] = static_cast<uint32_t>((dev_addr + offset) >> cpu_page_bits);
        }
    }
    std::unique_lock lock(guard);
    kind_map.Map(gpu_addr, gpu_addr + size, kind);
    return gpu_addr;
}

void MemoryManager::PrepareSmallPageMapping(GPUVAddr gpu_addr, size_t size) {
    if (size == 0) {
        return;
    }
    const GPUVAddr last = (gpu_addr + size - 1) & ~big_page_mask;
    for (GPUVAddr base = gpu_addr & ~big_page_mask; base <= last; base += big_page_size) {
        const EntryType old_entry = GetEntry<true>(base);
        if (old_entry == EntryType::SmallPages) {
            continue;
        }
        // Expand the whole old PTE before replacing a subrange, preserving its neighbours.
        if (old_entry == EntryType::Mapped) {
            const DAddr old_address = static_cast<DAddr>(big_page_table_dev[PageEntryIndex<true>(base)])
                                      << cpu_page_bits;
            PageTableOp<EntryType::Mapped>(base, old_address, big_page_size, GetPageKind(base));
        } else if (old_entry == EntryType::Reserved) {
            PageTableOp<EntryType::Reserved>(base, 0, big_page_size, PTEKind::INVALID);
        }
        SetEntry<true>(base, EntryType::SmallPages);
    }
}

template <MemoryManager::EntryType entry_type>
GPUVAddr MemoryManager::BigPageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr,
                                       size_t size, PTEKind kind)
{
    for (uint64_t offset{}; offset < size; offset += big_page_size)
    {
        const GPUVAddr current_gpu_addr = gpu_addr + offset;
        // A big PTE replaces the entire slot. Clear small PTEs so an unmap or sparse
        // mapping cannot expose stale entries when address translation falls back.
        if (GetEntry<true>(current_gpu_addr) == EntryType::SmallPages) {
            for (uint64_t small_offset{}; small_offset < big_page_size; small_offset += page_size) {
                SetEntry<false>(current_gpu_addr + small_offset, EntryType::Free);
            }
        }
        SetEntry<true>(current_gpu_addr, entry_type);
        if constexpr (entry_type == EntryType::Mapped)
        {
            const DAddr current_dev_addr = dev_addr + offset;
            const std::size_t index = PageEntryIndex<true>(current_gpu_addr);
            big_page_table_dev[index] = static_cast<uint32_t>(current_dev_addr >> cpu_page_bits);
            SetBigPageContinuous(index, IsHostContinuous(current_dev_addr));
        }

    }
    {
        std::unique_lock lock(guard);
        kind_map.Map(gpu_addr, gpu_addr + size, kind);
    }
    return gpu_addr;
}

void MemoryManager::BindRasterizer(VideoCore::RasterizerInterface * rasterizer_)
{
    rasterizer = rasterizer_;
}

GPUVAddr MemoryManager::Map(GPUVAddr gpu_addr, DAddr dev_addr, std::size_t size, PTEKind kind,
                            bool is_big_pages)
{
    MappingChangeScope mapping_change{mapping_generation, mapping_updates_in_progress};
    NotifyMappingChanged(gpu_addr, dev_addr, size, EntryType::Mapped, kind, is_big_pages);
    std::unique_lock<std::shared_mutex> pte_lock;
    if (VideoCommon::Coherence::PhysicalDependencyTracker::AnyEnabled()) [[unlikely]] {
        pte_lock = std::unique_lock<std::shared_mutex>{dependency_mapping_mutex};
    }
    if (is_big_pages) [[likely]]
    {
        return BigPageTableOp<EntryType::Mapped>(gpu_addr, dev_addr, size, kind);
    }
    PrepareSmallPageMapping(gpu_addr, size);
    return PageTableOp<EntryType::Mapped>(gpu_addr, dev_addr, size, kind);
}

std::optional<std::pair<GPUVAddr, std::size_t>> MemoryManager::GetSparseRegion(
    GPUVAddr gpu_addr) const
{
    if (!has_sparse_regions.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    std::unique_lock lock(guard);
    std::map<GPUVAddr, GPUVAddr>::const_iterator it = sparse_regions.upper_bound(gpu_addr);
    if (it == sparse_regions.begin()) {
        return std::nullopt;
    }
    --it;
    if (gpu_addr >= it->second) {
        return std::nullopt;
    }
    return std::make_pair(it->first, static_cast<std::size_t>(it->second - it->first));
}

GPUVAddr MemoryManager::MapSparse(GPUVAddr gpu_addr, std::size_t size, bool is_big_pages)
{
    {
        std::unique_lock lock(guard);
        GPUVAddr begin = gpu_addr;
        GPUVAddr end = gpu_addr + size;
        // Merge with the allocations this one overlaps
        std::map<GPUVAddr, GPUVAddr>::iterator it = sparse_regions.upper_bound(begin);
        if (it != sparse_regions.begin() && std::prev(it)->second > begin) {
            --it;
        }
        while (it != sparse_regions.end() && it->first < end) {
            begin = std::min(begin, it->first);
            end = std::max(end, it->second);
            it = sparse_regions.erase(it);
        }
        sparse_regions.emplace(begin, end);
        has_sparse_regions.store(true, std::memory_order_release);
    }
    MappingChangeScope mapping_change{mapping_generation, mapping_updates_in_progress};
    NotifyMappingChanged(gpu_addr, 0, size, EntryType::Reserved, PTEKind::INVALID, is_big_pages);
    std::unique_lock<std::shared_mutex> pte_lock;
    if (VideoCommon::Coherence::PhysicalDependencyTracker::AnyEnabled()) [[unlikely]] {
        pte_lock = std::unique_lock<std::shared_mutex>{dependency_mapping_mutex};
    }
    if (is_big_pages) [[likely]]
    {
        return BigPageTableOp<EntryType::Reserved>(gpu_addr, 0, size, PTEKind::INVALID);
    }
    PrepareSmallPageMapping(gpu_addr, size);
    return PageTableOp<EntryType::Reserved>(gpu_addr, 0, size, PTEKind::INVALID);
}

void MemoryManager::Unmap(GPUVAddr gpu_addr, std::size_t size)
{
    if (size == 0)
    {
        return;
    }
    {
        std::unique_lock lock(guard);
        const GPUVAddr unmap_end = gpu_addr + size;
        std::map<GPUVAddr, GPUVAddr>::iterator it = sparse_regions.upper_bound(gpu_addr);
        if (it != sparse_regions.begin() && std::prev(it)->second > gpu_addr) {
            --it;
        }
        while (it != sparse_regions.end() && it->first < unmap_end) {
            const GPUVAddr begin = it->first;
            const GPUVAddr end = it->second;
            it = sparse_regions.erase(it);
            if (begin < gpu_addr) {
                sparse_regions.emplace(begin, gpu_addr);
            }
            if (end > unmap_end) {
                it = sparse_regions.emplace(unmap_end, end).first;
                ++it;
            }
        }
        has_sparse_regions.store(!sparse_regions.empty(), std::memory_order_release);
    }
    MappingChangeScope mapping_change{mapping_generation, mapping_updates_in_progress};
    NotifyMappingChanged(gpu_addr, 0, size, EntryType::Free, PTEKind::INVALID, false);
    GetSubmappedRangeImpl<false>(gpu_addr, size, page_stash);

    for (const auto & [map_addr, map_size] : page_stash)
    {
        rasterizer->UnmapMemory(map_addr, map_size);
    }
    page_stash.clear();

    const GPUVAddr end = gpu_addr + size;
    const GPUVAddr first_end = std::min(end, Common::AlignUp(gpu_addr, big_page_size));
    std::unique_lock<std::shared_mutex> pte_lock;
    if (VideoCommon::Coherence::PhysicalDependencyTracker::AnyEnabled()) [[unlikely]] {
        pte_lock = std::unique_lock<std::shared_mutex>{dependency_mapping_mutex};
    }
    if (first_end > gpu_addr) {
        PrepareSmallPageMapping(gpu_addr, first_end - gpu_addr);
        PageTableOp<EntryType::Free>(gpu_addr, 0, first_end - gpu_addr, PTEKind::INVALID);
    }
    const GPUVAddr full_end = end & ~big_page_mask;
    if (full_end > first_end) {
        BigPageTableOp<EntryType::Free>(first_end, 0, full_end - first_end, PTEKind::INVALID);
    }
    const GPUVAddr last_start = std::max(first_end, full_end);
    if (end > last_start) {
        PrepareSmallPageMapping(last_start, end - last_start);
        PageTableOp<EntryType::Free>(last_start, 0, end - last_start, PTEKind::INVALID);
    }
}

void MemoryManager::FinishChanges()
{
    rasterizer->FinishGPUMemoryChanges();
}

MappingEffect MemoryManager::EffectOf(const MappingChange& change) const
{
    if (change.type == MappingChange::Type::Unmap)
    {
        return MappingEffect::RemovesMemory;
    }
    const bool maps_memory = change.type == MappingChange::Type::Map;
    MappingEffect effect = maps_memory ? MappingEffect::None : MappingEffect::KeepsMemory;
    const GPUVAddr end = change.gpu_addr + change.size;
    for (GPUVAddr addr = change.gpu_addr; addr < end;)
    {
        const EntryType big_entry = GetEntry<true>(addr);
        const bool is_big = big_entry != EntryType::SmallPages;
        const EntryType entry = is_big ? big_entry : GetEntry<false>(addr);
        if (entry != EntryType::Mapped)
        {
            effect = MappingEffect::KeepsMemory;
        }
        else
        {
            const DAddr dev_addr = change.dev_addr + (addr - change.gpu_addr);
            if (!maps_memory || GpuToCpuAddress(addr) != dev_addr)
            {
                return MappingEffect::RemovesMemory;
            }
            // The device address of a big page is only aligned to a CPU page
            if (is_big != change.is_big_pages || GetPageKind(addr) != change.kind ||
                (is_big && IsBigPageContinuous(PageEntryIndex<true>(addr)) !=
                               IsHostContinuous(dev_addr - (addr & big_page_mask))))
            {
                effect = MappingEffect::KeepsMemory;
            }
        }
        addr = is_big ? (addr & ~big_page_mask) + big_page_size : addr + page_size;
    }
    return effect;
}

std::optional<DAddr> MemoryManager::GpuToCpuAddress(GPUVAddr gpu_addr) const
{
    if (!IsWithinGPUAddressRange(gpu_addr)) [[unlikely]]
    {
        return std::nullopt;
    }
    const EntryType big_entry = GetEntry<true>(gpu_addr);
    if (big_entry != EntryType::Mapped) [[unlikely]]
    {
        if (big_entry != EntryType::SmallPages || GetEntry<false>(gpu_addr) != EntryType::Mapped)
        {
            return std::nullopt;
        }

        const DAddr dev_addr_base = static_cast<DAddr>(page_table[PageEntryIndex<false>(gpu_addr)])
                                    << cpu_page_bits;
        return dev_addr_base + (gpu_addr & page_mask);
    }

    const DAddr dev_addr_base =
        static_cast<DAddr>(big_page_table_dev[PageEntryIndex<true>(gpu_addr)]) << cpu_page_bits;
    return dev_addr_base + (gpu_addr & big_page_mask);
}

std::optional<DAddr> MemoryManager::GpuToCpuAddress(GPUVAddr addr, std::size_t size) const
{
    if (size == 0 || !IsWithinGPUAddressRange(addr)) [[unlikely]]
    {
        return std::nullopt;
    }
    const std::size_t clamped_size = std::min<std::size_t>(size, address_space_size - addr);
    size_t page_index{addr >> page_bits};
    const size_t page_last{(addr + clamped_size + page_size - 1) >> page_bits};
    const size_t small_per_big = static_cast<size_t>(big_page_size >> page_bits);
    while (page_index < page_last)
    {
        const GPUVAddr current = static_cast<GPUVAddr>(page_index) << page_bits;
        const EntryType big_entry = GetEntry<true>(current);
        if (big_entry == EntryType::Mapped)
        {
            const DAddr dev_addr_base =
                static_cast<DAddr>(big_page_table_dev[PageEntryIndex<true>(current)])
                << cpu_page_bits;
            return dev_addr_base + (current & big_page_mask);
        }
        if (big_entry != EntryType::SmallPages)
        {
            page_index = (page_index & ~(small_per_big - 1)) + small_per_big;
            continue;
        }
        if (GetEntry<false>(current) == EntryType::Mapped)
        {
            const DAddr dev_addr_base =
                static_cast<DAddr>(page_table[PageEntryIndex<false>(current)]) << cpu_page_bits;
            return dev_addr_base + (current & page_mask);
        }
        ++page_index;
    }
    return std::nullopt;
}

template <typename T>
T MemoryManager::Read(GPUVAddr addr) const
{
    if (const uint8_t* page_pointer{GetPointer(addr)}; page_pointer)
    {
        // NOTE: Avoid adding any extra logic to this fast-path block
        T value;
        std::memcpy(&value, page_pointer, sizeof(T));
        return value;
    }

    ASSERT(false);

    return {};
}

template <typename T>
void MemoryManager::Write(GPUVAddr addr, T data)
{
    if (uint8_t* page_pointer{GetPointer(addr)}; page_pointer)
    {
        // NOTE: Avoid adding any extra logic to this fast-path block
        std::memcpy(page_pointer, &data, sizeof(T));
        return;
    }

    ASSERT(false);
}

template uint8_t MemoryManager::Read<uint8_t>(GPUVAddr addr) const;
template uint16_t MemoryManager::Read<uint16_t>(GPUVAddr addr) const;
template uint32_t MemoryManager::Read<uint32_t>(GPUVAddr addr) const;
template uint64_t MemoryManager::Read<uint64_t>(GPUVAddr addr) const;
template void MemoryManager::Write<uint8_t>(GPUVAddr addr, uint8_t data);
template void MemoryManager::Write<uint16_t>(GPUVAddr addr, uint16_t data);
template void MemoryManager::Write<uint32_t>(GPUVAddr addr, uint32_t data);
template void MemoryManager::Write<uint64_t>(GPUVAddr addr, uint64_t data);

uint8_t * MemoryManager::GetPointer(GPUVAddr gpu_addr)
{
    const std::optional<DAddr> address{GpuToCpuAddress(gpu_addr)};
    if (!address)
    {
        return {};
    }

    return memory.GetPointer<uint8_t>(*address);
}

const uint8_t * MemoryManager::GetPointer(GPUVAddr gpu_addr) const
{
    const std::optional<DAddr> address{GpuToCpuAddress(gpu_addr)};
    if (!address)
    {
        return {};
    }

    return memory.GetPointer<uint8_t>(*address);
}

#ifdef _MSC_VER // no need for gcc / clang but msvc's compiler is more conservative with inlining.
#pragma inline_recursion(on)
#endif

template <bool is_big_pages, typename FuncMapped, typename FuncReserved, typename FuncUnmapped>
inline void MemoryManager::MemoryOperation(GPUVAddr gpu_src_addr, std::size_t size, FuncMapped && func_mapped, FuncReserved && func_reserved, FuncUnmapped && func_unmapped) const
{
    using FuncMappedReturn =
        typename std::invoke_result<FuncMapped, std::size_t, std::size_t, std::size_t>::type;
    using FuncReservedReturn =
        typename std::invoke_result<FuncReserved, std::size_t, std::size_t, std::size_t>::type;
    using FuncUnmappedReturn =
        typename std::invoke_result<FuncUnmapped, std::size_t, std::size_t, std::size_t>::type;
    static constexpr bool BOOL_BREAK_MAPPED = std::is_same_v<FuncMappedReturn, bool>;
    static constexpr bool BOOL_BREAK_RESERVED = std::is_same_v<FuncReservedReturn, bool>;
    static constexpr bool BOOL_BREAK_UNMAPPED = std::is_same_v<FuncUnmappedReturn, bool>;
    uint64_t used_page_size;
    uint64_t used_page_mask;
    uint64_t used_page_bits;
    if constexpr (is_big_pages)
    {
        used_page_size = big_page_size;
        used_page_mask = big_page_mask;
        used_page_bits = big_page_bits;
    }
    else
    {
        used_page_size = page_size;
        used_page_mask = page_mask;
        used_page_bits = page_bits;
    }
    std::size_t remaining_size{size};
    std::size_t page_index{gpu_src_addr >> used_page_bits};
    std::size_t page_offset{gpu_src_addr & used_page_mask};
    GPUVAddr current_address = gpu_src_addr;

    while (remaining_size > 0)
    {
        const std::size_t copy_amount{
            std::min(static_cast<std::size_t>(used_page_size) - page_offset, remaining_size)};
        EntryType entry = GetEntry<is_big_pages>(current_address);
        if (entry == EntryType::Mapped) [[likely]]
        {
            if constexpr (BOOL_BREAK_MAPPED)
            {
                if (func_mapped(page_index, page_offset, copy_amount))
                {
                    return;
                }
            }
            else
            {
                func_mapped(page_index, page_offset, copy_amount);
            }
        }
        else if (entry == EntryType::Reserved)
        {
            if constexpr (BOOL_BREAK_RESERVED)
            {
                if (func_reserved(page_index, page_offset, copy_amount))
                {
                    return;
                }
            }
            else
            {
                func_reserved(page_index, page_offset, copy_amount);
            }
        }
        else [[unlikely]]
        {
            if constexpr (BOOL_BREAK_UNMAPPED)
            {
                if (func_unmapped(page_index, page_offset, copy_amount))
                {
                    return;
                }
            }
            else
            {
                func_unmapped(page_index, page_offset, copy_amount);
            }
        }
        page_index++;
        page_offset = 0;
        remaining_size -= copy_amount;
        current_address += copy_amount;
    }
}

template <bool is_safe>
void MemoryManager::ReadBlockImpl(GPUVAddr gpu_src_addr, void * dest_buffer, std::size_t size, [[maybe_unused]] VideoCommon::CacheType which) const
{
    auto set_to_zero = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset, std::size_t copy_amount) {
        std::memset(dest_buffer, 0, copy_amount);
        dest_buffer = static_cast<uint8_t *>(dest_buffer) + copy_amount;
    };
    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if constexpr (is_safe)
        {
            rasterizer->FlushRegion(dev_addr_base, copy_amount, which);
        }
        if (const uint8_t * physical = memory.GetPointer<uint8_t>(dev_addr_base)) [[likely]]
        {
            std::memcpy(dest_buffer, physical, copy_amount);
        }
        else
        {
            // The device page was unmapped: zero fill like the unsafe read
            memory.ReadBlockUnsafe(dev_addr_base, dest_buffer, copy_amount);
        }
        dest_buffer = static_cast<uint8_t *>(dest_buffer) + copy_amount;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if constexpr (is_safe)
        {
            rasterizer->FlushRegion(dev_addr_base, copy_amount, which);
        }
        if (!IsBigPageContinuous(page_index)) [[unlikely]]
        {
            memory.ReadBlockUnsafe(dev_addr_base, dest_buffer, copy_amount);
        }
        else
        {
            if (const uint8_t * physical = memory.GetPointer<uint8_t>(dev_addr_base)) [[likely]]
            {
                std::memcpy(dest_buffer, physical, copy_amount);
            }
            else
            {
                memory.ReadBlockUnsafe(dev_addr_base, dest_buffer, copy_amount);
            }
        }
        dest_buffer = static_cast<uint8_t *>(dest_buffer) + copy_amount;
    };
    auto read_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, set_to_zero, set_to_zero);
    };
    MemoryOperation<true>(gpu_src_addr, size, mapped_big, set_to_zero, read_short_pages);
}

void MemoryManager::ReadBlock(GPUVAddr gpu_src_addr, void * dest_buffer, std::size_t size, VideoCommon::CacheType which) const
{
    ReadBlockImpl<true>(gpu_src_addr, dest_buffer, size, which);
}

void MemoryManager::ReadBlockUnsafe(GPUVAddr gpu_src_addr, void * dest_buffer, const std::size_t size) const
{
    ReadBlockImpl<false>(gpu_src_addr, dest_buffer, size, VideoCommon::CacheType::None);
}

bool MemoryManager::MatchesBlockUnsafe(GPUVAddr gpu_addr, std::span<const uint8_t> expected) const
{
    bool mismatch = false;
    const auto compare = [&](const uint8_t* bytes, size_t count) {
        mismatch = std::memcmp(expected.data(), bytes, count) != 0;
        expected = expected.subspan(count);
        return mismatch;
    };
    const auto compare_device = [&](DAddr address, size_t count, bool contiguous) {
        if (const uint8_t* bytes = contiguous ? memory.GetPointer<uint8_t>(address) : nullptr) {
            return compare(bytes, count);
        }
        // A single GPU page may still span fragmented or unmapped device pages.
        thread_local std::vector<uint8_t> scratch;
        scratch.resize(count);
        memory.ReadBlockUnsafe(address, scratch.data(), count);
        return compare(scratch.data(), count);
    };
    const auto compare_zeroes = [&](size_t, size_t, size_t count) {
        static constexpr std::array<uint8_t, 4096> zeroes{};
        while (count != 0) {
            const size_t chunk = std::min(count, zeroes.size());
            if (compare(zeroes.data(), chunk)) {
                return true;
            }
            count -= chunk;
        }
        return false;
    };
    const auto compare_small = [&](size_t page, size_t offset, size_t count) {
        const DAddr address = (static_cast<DAddr>(page_table[page]) << cpu_page_bits) + offset;
        return compare_device(address, count, true);
    };
    const auto compare_big = [&](size_t page, size_t offset, size_t count) {
        const DAddr address =
            (static_cast<DAddr>(big_page_table_dev[page]) << cpu_page_bits) + offset;
        return compare_device(address, count, IsBigPageContinuous(page));
    };
    const auto compare_small_pages = [&](size_t page, size_t offset, size_t count) {
        MemoryOperation<false>((page << big_page_bits) + offset, count, compare_small,
                               compare_zeroes, compare_zeroes);
        return mismatch;
    };
    MemoryOperation<true>(gpu_addr, expected.size(), compare_big, compare_zeroes,
                          compare_small_pages);
    return !mismatch;
}

template <bool is_safe, bool record_range>
std::optional<DAddr> MemoryManager::WriteBlockImpl(GPUVAddr gpu_dest_addr, const void * src_buffer, std::size_t size,
                                   [[maybe_unused]] VideoCommon::CacheType which)
{
    std::optional<DAddr> single_range;
    auto record = [&](DAddr address, std::size_t copy_amount) {
        if constexpr (record_range)
        {
            if (copy_amount == size)
            {
                single_range = address;
            }
        }
    };
    auto just_advance = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset, std::size_t copy_amount) {
        src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
    };
    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if constexpr (is_safe)
        {
            rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
        }
        record(dev_addr_base, copy_amount);
        memory.PrepareEngineWrite(dev_addr_base, copy_amount);
        // A delayed readback can complete after the guest memory was unmapped at shutdown.
        if (uint8_t * physical = memory.GetPointer<uint8_t>(dev_addr_base))
        {
            std::memcpy(physical, src_buffer, copy_amount);
        }
        src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if constexpr (is_safe)
        {
            rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
        }
        record(dev_addr_base, copy_amount);
        memory.PrepareEngineWrite(dev_addr_base, copy_amount);
        if (!IsBigPageContinuous(page_index)) [[unlikely]]
        {
            memory.WriteBlockUnsafe(dev_addr_base, src_buffer, copy_amount);
        }
        else if (uint8_t * physical = memory.GetPointer<uint8_t>(dev_addr_base))
        {
            std::memcpy(physical, src_buffer, copy_amount);
        }
        src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
    };
    auto write_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, just_advance, just_advance);
    };
    MemoryOperation<true>(gpu_dest_addr, size, mapped_big, just_advance, write_short_pages);
    return single_range;
}

void MemoryManager::WriteBlock(GPUVAddr gpu_dest_addr, const void * src_buffer, std::size_t size, VideoCommon::CacheType which)
{
    WriteBlockImpl<true>(gpu_dest_addr, src_buffer, size, which);
}

void MemoryManager::WriteBlockUnsafe(GPUVAddr gpu_dest_addr, const void * src_buffer, std::size_t size)
{
    WriteBlockImpl<false>(gpu_dest_addr, src_buffer, size, VideoCommon::CacheType::None);
}

void MemoryManager::WriteBlockForGpuReadback(GPUVAddr gpu_dest_addr, const void * src_buffer,
                                             std::size_t size)
{
    auto just_advance = [&]([[maybe_unused]] std::size_t page_index,
                            [[maybe_unused]] std::size_t offset,
                            std::size_t copy_amount) {
        src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
    };
    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        memory.WriteBlockForGpuReadback(dev_addr_base, src_buffer, copy_amount);
        src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        memory.WriteBlockForGpuReadback(dev_addr_base, src_buffer, copy_amount);
        src_buffer = static_cast<const uint8_t *>(src_buffer) + copy_amount;
    };
    auto write_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, just_advance, just_advance);
    };
    MemoryOperation<true>(gpu_dest_addr, size, mapped_big, just_advance, write_short_pages);
}

bool MemoryManager::TryRunInPlaceGpuReadback(GPUVAddr gpu_dest_addr, std::size_t size,
                                             void (*fn)(uint8_t*, uint64_t, void*), void* user)
{
    if (!IsContinuousRange(gpu_dest_addr, size))
    {
        return false;
    }
    const std::optional<DAddr> dev_addr = GpuToCpuAddress(gpu_dest_addr);
    if (!dev_addr)
    {
        return false;
    }
    return memory.TryRunInPlaceGpuReadback(*dev_addr, size, fn, user);
}

void MemoryManager::WriteBlockCached(GPUVAddr gpu_dest_addr, const void * src_buffer, std::size_t size)
{
    WriteBlockImpl<false>(gpu_dest_addr, src_buffer, size, VideoCommon::CacheType::None);
    accumulator->Add(gpu_dest_addr, size);
    accumulated_other_than_const_buffers = true;
}

std::optional<DAddr> MemoryManager::WriteConstBufferCached(GPUVAddr gpu_dest_addr,
                                                          const void * src_buffer,
                                                          std::size_t size)
{
    constexpr uint64_t device_page_size = uint64_t{1} << cpu_page_bits;
    const uint64_t offset = gpu_dest_addr & big_page_mask;
    const bool within_one_device_page =
        size != 0 && size <= device_page_size - (offset & (device_page_size - 1)) &&
        size <= big_page_size - offset;
    if (within_one_device_page && IsWithinGPUAddressRange(gpu_dest_addr) &&
        GetEntry<true>(gpu_dest_addr) == EntryType::Mapped)
    {
        // One device page is contiguous even when the large page is not
        const DAddr address =
            (static_cast<DAddr>(big_page_table_dev[PageEntryIndex<true>(gpu_dest_addr)])
             << cpu_page_bits) + offset;
        memory.PrepareEngineWrite(address, size);
        if (uint8_t * physical = memory.GetPointer<uint8_t>(address))
        {
            std::memcpy(physical, src_buffer, size);
        }
        accumulator->Add(gpu_dest_addr, size);
        return address;
    }
    const std::optional<DAddr> single_range = WriteBlockImpl<false, true>(
        gpu_dest_addr, src_buffer, size, VideoCommon::CacheType::None);
    accumulator->Add(gpu_dest_addr, size);
    if (single_range)
    {
        return single_range;
    }
    const std::optional<DAddr> address = GpuToCpuAddress(gpu_dest_addr);
    return address && IsContinuousRange(gpu_dest_addr, size) ? address : std::nullopt;
}

void MemoryManager::PrepareEngineWrite(GPUVAddr gpu_addr, uint64_t size)
{
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) {};

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        memory.PrepareEngineWrite((static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset, copy_amount);
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        memory.PrepareEngineWrite((static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset, copy_amount);
    };
    auto prepare_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, do_nothing, do_nothing);
    };
    MemoryOperation<true>(gpu_addr, size, mapped_big, do_nothing, prepare_short_pages);
}

void MemoryManager::FlushRegion(GPUVAddr gpu_addr, size_t size, VideoCommon::CacheType which) const
{
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) {};

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        rasterizer->FlushRegion(dev_addr_base, copy_amount, which);
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        rasterizer->FlushRegion(dev_addr_base, copy_amount, which);
    };
    auto flush_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, do_nothing, do_nothing);
    };
    MemoryOperation<true>(gpu_addr, size, mapped_big, do_nothing, flush_short_pages);
}

void MemoryManager::FetchDeferredReadbacks(GPUVAddr gpu_addr, size_t size) const
{
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) {};
    const auto fetch = [&](DAddr addr, std::size_t amount) {
        if (rasterizer->MayDeferReadback(addr, amount)) [[unlikely]] {
            rasterizer->FetchDeferredReadbacks(addr, amount);
        }
    };
    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        fetch((static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset, copy_amount);
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        fetch((static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset,
              copy_amount);
    };
    auto fetch_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, do_nothing, do_nothing);
    };
    MemoryOperation<true>(gpu_addr, size, mapped_big, do_nothing, fetch_short_pages);
}

bool MemoryManager::IsMemoryDirty(GPUVAddr gpu_addr, size_t size,
                                  VideoCommon::CacheType which) const
{
    bool result = false;
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) { return false; };

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        result |= rasterizer->MustFlushRegion(dev_addr_base, copy_amount, which);
        return result;
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        result |= rasterizer->MustFlushRegion(dev_addr_base, copy_amount, which);
        return result;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, do_nothing, do_nothing);
        return result;
    };
    MemoryOperation<true>(gpu_addr, size, mapped_big, do_nothing, check_short_pages);
    return result;
}

std::optional<DAddr> MemoryManager::GpuToCpuAddressClamped(GPUVAddr gpu_addr, uint32_t& size) const
{
    // Bind fast path: a range inside one mapped big page is linear, so the translation
    // already read is the whole answer.
    if (size != 0 && IsWithinGPUAddressRange(gpu_addr) &&
        size <= big_page_size - (gpu_addr & big_page_mask) &&
        GetEntry<true>(gpu_addr) == EntryType::Mapped) [[likely]]
    {
        return (static_cast<DAddr>(big_page_table_dev[PageEntryIndex<true>(gpu_addr)])
                << cpu_page_bits) + (gpu_addr & big_page_mask);
    }
    const std::optional<DAddr> device_addr = GpuToCpuAddress(gpu_addr);
    size = device_addr ? static_cast<uint32_t>(MaxContinuousRange(gpu_addr, size)) : 0;
    return device_addr;
}

size_t MemoryManager::MaxContinuousRange(GPUVAddr gpu_addr, size_t size) const
{
    if (!IsWithinGPUAddressRange(gpu_addr)) [[unlikely]] {
        return 0;
    }
    // Nothing is mapped past the address space, and the page walk below must not index past it.
    size = std::min<size_t>(size, address_space_size - gpu_addr);
    if (size <= page_size - (gpu_addr & page_mask)) {
        return IsContinuousRange(gpu_addr, size) ? size : 0;
    }
    // Uniform and vertex buffers are checked on every bind and rarely span more than two big
    // pages. When the first one is mapped, read the answer from the big page table: the same
    // result as the walk below, without the walk or its cache.
    const GPUVAddr last_addr = gpu_addr + size - 1;
    const size_t first_big = gpu_addr >> big_page_bits;
    if ((last_addr >> big_page_bits) - first_big <= 1 && IsWithinGPUAddressRange(last_addr) &&
        GetEntry<true>(gpu_addr) == EntryType::Mapped) {
        const size_t head = big_page_size - (gpu_addr & big_page_mask);
        if (size <= head) {
            return size;
        }
        const GPUVAddr next = gpu_addr + head;
        const EntryType next_entry = GetEntry<true>(next);
        if (next_entry == EntryType::Mapped) {
            const uint32_t linear_next = big_page_table_dev[first_big] +
                                    static_cast<uint32_t>(big_page_size >> cpu_page_bits);
            return big_page_table_dev[first_big + 1] == linear_next ? size : head;
        }
        // A buffer bound past the end of its mapping: stop at the big page boundary,
        // unless small pages continue it there, which the walk handles.
        if (next_entry == EntryType::Reserved || GetEntry<false>(next) != EntryType::Mapped) {
            return head;
        }
    }
    thread_local ContinuousRangeCache cache;
    const uint64_t generation = mapping_generation.load(std::memory_order_acquire);
    if (cache.ContainsStableMapping(unique_identifier, generation, gpu_addr, size,
                                    mapping_generation, mapping_updates_in_progress)) {
        return size;
    }
    std::optional<DAddr> old_page_addr{};
    size_t range_so_far = 0;
    bool result{false};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    std::size_t copy_amount) {
        result = true;
        return true;
    };
    auto short_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base)
        {
            result = true;
            return true;
        }
        range_so_far += copy_amount;
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto big_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base)
        {
            return true;
        }
        range_so_far += copy_amount;
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, short_check, fail, fail);
        return result;
    };
    MemoryOperation<true>(gpu_addr, size, big_check, fail, check_short_pages);
    // Cache only a fully verified range. A partial prefix still needs the original
    // walk to locate its boundary, and results from an active remap are not retained.
    if (range_so_far == size &&
        mapping_updates_in_progress.load(std::memory_order_acquire) == 0 &&
        mapping_generation.load(std::memory_order_acquire) == generation) {
        cache.Remember(unique_identifier, generation, gpu_addr, size);
    }
    return range_so_far;
}

size_t MemoryManager::GetMemoryLayoutSize(GPUVAddr gpu_addr, size_t max_size) const
{
    // Draws ask for the same few allocations again and again
    thread_local ContinuousRangeCache cache;
    const uint64_t generation = mapping_generation.load(std::memory_order_acquire);
    const auto is_stable = [&] {
        return mapping_updates_in_progress.load(std::memory_order_acquire) == 0 &&
               mapping_generation.load(std::memory_order_acquire) == generation;
    };
    if (const size_t size = cache.BytesFrom(unique_identifier, generation, gpu_addr);
        size != 0 && is_stable()) {
        return size;
    }
    size_t size;
    {
        std::unique_lock lock(guard);
        size = kind_map.GetContinuousSizeFrom(gpu_addr);
    }
    if (is_stable()) {
        cache.Remember(unique_identifier, generation, gpu_addr, size);
    }
    return size;
}

void MemoryManager::InvalidateRegion(GPUVAddr gpu_addr, size_t size, VideoCommon::CacheType which) const
{
    auto do_nothing = [&]([[maybe_unused]] std::size_t page_index,
                          [[maybe_unused]] std::size_t offset,
                          [[maybe_unused]] std::size_t copy_amount) {};

    auto mapped_normal = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
    };
    auto mapped_big = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base = (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        rasterizer->InvalidateRegion(dev_addr_base, copy_amount, which);
    };
    auto invalidate_short_pages = [&](std::size_t page_index, std::size_t offset,
                                      std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, mapped_normal, do_nothing, do_nothing);
    };
    MemoryOperation<true>(gpu_addr, size, mapped_big, do_nothing, invalidate_short_pages);
}

void MemoryManager::CopyBlock(GPUVAddr gpu_dest_addr, GPUVAddr gpu_src_addr, std::size_t size,
                              VideoCommon::CacheType which)
{
    Tegra::Memory::GpuGuestMemory<uint8_t, GuestMemoryFlags::SafeRead> data(*this, gpu_src_addr, size);
    FlushRegion(gpu_dest_addr, size, which);
    WriteBlock(gpu_dest_addr, data.data(), size);
}

bool MemoryManager::IsGranularRange(GPUVAddr gpu_addr, std::size_t size) const
{
    if (GetEntry<true>(gpu_addr) == EntryType::Mapped) [[likely]]
    {
        size_t page_index = gpu_addr >> big_page_bits;
        if (IsBigPageContinuous(page_index)) [[likely]]
        {
            // The offset within the big page comes from the address, not the page index
            const std::size_t page{static_cast<std::size_t>(gpu_addr & big_page_mask) + size};
            return page <= big_page_size;
        }
        const std::size_t page{(gpu_addr & Core::DEVICE_PAGEMASK) + size};
        return page <= Core::DEVICE_PAGESIZE;
    }
    if (GetEntry<false>(gpu_addr) != EntryType::Mapped)
    {
        return false;
    }
    const std::size_t page{(gpu_addr & Core::DEVICE_PAGEMASK) + size};
    return page <= Core::DEVICE_PAGESIZE;
}

bool MemoryManager::IsContinuousRange(GPUVAddr gpu_addr, std::size_t size) const
{
    if (size == 0) {
        return true;
    }
    if (!IsWithinGPUAddressRange(gpu_addr) || size > address_space_size - gpu_addr) [[unlikely]] {
        return false;
    }
    // A range contained in one small page cannot have a discontinuity. Read its
    // mapping directly instead of consulting the multi-page result cache.
    if (size <= page_size - (gpu_addr & page_mask)) {
        const EntryType big_entry = GetEntry<true>(gpu_addr);
        return big_entry == EntryType::Mapped ||
               (big_entry != EntryType::Reserved &&
                GetEntry<false>(gpu_addr) == EntryType::Mapped);
    }
    thread_local ContinuousRangeCache cache;
    const uint64_t generation = mapping_generation.load(std::memory_order_acquire);
    if (cache.ContainsStableMapping(unique_identifier, generation, gpu_addr, size,
                                    mapping_generation, mapping_updates_in_progress)) {
        return true;
    }
    std::optional<DAddr> old_page_addr{};
    bool result{true};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    std::size_t copy_amount) {
        result = false;
        return true;
    };
    auto short_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base)
        {
            result = false;
            return true;
        }
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto big_check = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr && *old_page_addr != dev_addr_base)
        {
            result = false;
            return true;
        }
        old_page_addr = {dev_addr_base + copy_amount};
        return false;
    };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, short_check, fail, fail);
        return !result;
    };
    MemoryOperation<true>(gpu_addr, size, big_check, fail, check_short_pages);
    if (result && mapping_updates_in_progress.load(std::memory_order_acquire) == 0 &&
        mapping_generation.load(std::memory_order_acquire) == generation) {
        cache.Remember(unique_identifier, generation, gpu_addr, size);
    }
    return result;
}

bool MemoryManager::IsFullyMappedRange(GPUVAddr gpu_addr, std::size_t size) const
{
    bool result{true};
    auto fail = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    [[maybe_unused]] std::size_t copy_amount) {
        result = false;
        return true;
    };
    auto pass = [&]([[maybe_unused]] std::size_t page_index, [[maybe_unused]] std::size_t offset,
                    [[maybe_unused]] std::size_t copy_amount) { return false; };
    auto check_short_pages = [&](std::size_t page_index, std::size_t offset,
                                 std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, pass, pass, fail);
        return !result;
    };
    MemoryOperation<true>(gpu_addr, size, pass, fail, check_short_pages);
    return result;
}

boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32>
MemoryManager::GetSubmappedRange(GPUVAddr gpu_addr, std::size_t size) const
{
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> result{};
    GetSubmappedRangeImpl<true>(gpu_addr, size, result);
    return result;
}

boost::container::small_vector<std::pair<DAddr, std::size_t>, 32>
MemoryManager::GetSubmappedDeviceRange(GPUVAddr gpu_addr, std::size_t size) const
{
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> result{};
    if (!IsWithinGPUAddressRange(gpu_addr))
    {
        return result;
    }
    GetSubmappedRangeImpl<false>(gpu_addr, std::min<std::size_t>(size, address_space_size - gpu_addr), result);
    return result;
}

template <bool is_gpu_address>
void MemoryManager::GetSubmappedRangeImpl(GPUVAddr gpu_addr, std::size_t size, boost::container::small_vector<std::pair<std::conditional_t<is_gpu_address, GPUVAddr, DAddr>, std::size_t>, 32> & result) const
{
    std::optional<std::pair<std::conditional_t<is_gpu_address, GPUVAddr, DAddr>, std::size_t>>
        last_segment{};
    std::optional<DAddr> old_page_addr{};
    const auto split = [&last_segment, &result]([[maybe_unused]] std::size_t page_index,
                                                [[maybe_unused]] std::size_t offset,
                                                [[maybe_unused]] std::size_t copy_amount) {
        if (last_segment)
        {
            result.push_back(*last_segment);
            last_segment = std::nullopt;
        }
    };
    const auto extend_size_big = [this, &split, &old_page_addr,
                                  &last_segment](std::size_t page_index, std::size_t offset,
                                                 std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(big_page_table_dev[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr)
        {
            if (*old_page_addr != dev_addr_base)
            {
                split(0, 0, 0);
            }
        }
        old_page_addr = {dev_addr_base + copy_amount};
        if (!last_segment)
        {
            if constexpr (is_gpu_address)
            {
                const GPUVAddr new_base_addr = (page_index << big_page_bits) + offset;
                last_segment = {new_base_addr, copy_amount};
            }
            else
            {
                last_segment = {dev_addr_base, copy_amount};
            }
        }
        else
        {
            last_segment->second += copy_amount;
        }
    };
    const auto extend_size_short = [this, &split, &old_page_addr,
                                    &last_segment](std::size_t page_index, std::size_t offset,
                                                   std::size_t copy_amount) {
        const DAddr dev_addr_base =
            (static_cast<DAddr>(page_table[page_index]) << cpu_page_bits) + offset;
        if (old_page_addr)
        {
            if (*old_page_addr != dev_addr_base)
            {
                split(0, 0, 0);
            }
        }
        old_page_addr = {dev_addr_base + copy_amount};
        if (!last_segment)
        {
            if constexpr (is_gpu_address)
            {
                const GPUVAddr new_base_addr = (page_index << page_bits) + offset;
                last_segment = {new_base_addr, copy_amount};
            }
            else
            {
                last_segment = {dev_addr_base, copy_amount};
            }
        }
        else
        {
            last_segment->second += copy_amount;
        }
    };
    auto do_short_pages = [&](std::size_t page_index, std::size_t offset, std::size_t copy_amount) {
        GPUVAddr base = (page_index << big_page_bits) + offset;
        MemoryOperation<false>(base, copy_amount, extend_size_short, split, split);
    };
    MemoryOperation<true>(gpu_addr, size, extend_size_big, split, do_short_pages);
    split(0, 0, 0);
}

void MemoryManager::FlushCaching()
{
    if (!accumulator->AnyAccumulated())
    {
        return;
    }
    accumulator->Callback([this](GPUVAddr addr, size_t size) {
        GetSubmappedRangeImpl<false>(addr, size, page_stash2);
    });
    if (std::exchange(accumulated_other_than_const_buffers, false))
    {
        rasterizer->InnerInvalidation(page_stash2);
    }
    else
    {
        rasterizer->InnerConstBufferInvalidation(page_stash2);
    }
    page_stash2.clear();
    accumulator->Clear();
}

const uint8_t * MemoryManager::GetSpan(const GPUVAddr src_addr, const std::size_t size) const
{
    if (!IsContinuousRange(src_addr, size))
    {
        return nullptr;
    }
    std::optional<DAddr> dev_addr = GpuToCpuAddress(src_addr);
    if (dev_addr)
    {
        return memory.GetSpan(*dev_addr, size);
    }
    return nullptr;
}

uint8_t * MemoryManager::GetSpan(const GPUVAddr src_addr, const std::size_t size)
{
    if (!IsContinuousRange(src_addr, size))
    {
        return nullptr;
    }
    std::optional<DAddr> dev_addr = GpuToCpuAddress(src_addr);
    if (dev_addr)
    {
        return memory.GetSpan(*dev_addr, size);
    }
    return nullptr;
}

MemoryManagerRegistry::MemoryManagerRegistry() :
    m_nextMemoryManager(1)
{
}

uint32_t MemoryManagerRegistry::AddMemoryManager(std::shared_ptr<Tegra::MemoryManager> & gmmu)
{
    uint32_t id = m_nextMemoryManager.fetch_add(1);
    m_memoryManagers[id] = gmmu;
    return id;
}

std::shared_ptr<Tegra::MemoryManager> MemoryManagerRegistry::GetMemoryManager(uint32_t id)
{
    MemoryManagers::const_iterator it = m_memoryManagers.find(id);
    return (it != m_memoryManagers.end()) ? it->second : nullptr;
}

uint32_t MemoryManagerRegistry::IdOf(const Tegra::MemoryManager * gmmu) const
{
    for (const auto & [id, memory_manager] : m_memoryManagers)
    {
        if (memory_manager.get() == gmmu)
        {
            return id;
        }
    }
    return 0;
}

void MemoryManagerRegistry::UnmapAll()
{
    for (const auto & [id, memory_manager] : m_memoryManagers)
    {
        memory_manager->UnmapAll();
    }
}

void MemoryManagerRegistry::Serialize(Common::StateArchive & ar, MaxwellDeviceMemoryManager & memory, VideoCore::RasterizerInterface * rasterizer)
{
    uint32_t next = m_nextMemoryManager;
    std::vector<uint32_t> ids;
    for (const auto & [id, memory_manager] : m_memoryManagers)
    {
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    ar(next, ids);
    if (ar.IsLoading())
    {
        // An id is never given twice.
        m_nextMemoryManager = std::max<uint32_t>(m_nextMemoryManager, next);
    }
    for (const uint32_t id : ids)
    {
        std::shared_ptr<Tegra::MemoryManager> & memory_manager = m_memoryManagers[id];
        MemoryManager::Layout layout = memory_manager ? memory_manager->GetLayout() : MemoryManager::Layout{};
        ar(layout);
        if (ar.IsLoading())
        {
            if (layout.address_space_bits > 40 || layout.page_bits < 12 || layout.big_page_bits < layout.page_bits || layout.big_page_bits > 17)
            {
                throw Common::StateError("The state is damaged: wrong GPU address space");
            }
            if (!memory_manager || memory_manager->GetLayout() != layout)
            {
                if (memory_manager)
                {
                    m_replaced.push_back(std::move(memory_manager));
                }
                memory_manager = std::make_shared<Tegra::MemoryManager>(memory, layout.address_space_bits, layout.split_address, layout.big_page_bits, layout.page_bits);
                memory_manager->BindRasterizer(rasterizer);
            }
        }
        memory_manager->Serialize(ar);
    }
}

std::vector<MemoryManager::Run> MemoryManager::Runs() const
{
    std::vector<Run> runs;
    const auto add = [&](GPUVAddr gpu_addr, DAddr dev_addr, uint64_t size, EntryType type, bool is_big_pages) {
        const PTEKind kind = kind_map.GetValueAt(gpu_addr);
        if (!runs.empty())
        {
            Run & last = runs.back();
            if (last.gpu_addr + last.size == gpu_addr && last.type == type && last.kind == kind &&
                last.is_big_pages == is_big_pages &&
                (type != EntryType::Mapped || last.dev_addr + last.size == dev_addr))
            {
                last.size += size;
                return;
            }
        }
        runs.push_back({gpu_addr, dev_addr, size, kind, type, is_big_pages});
    };

    const uint64_t big_pages = address_space_size >> big_page_bits;
    for (uint64_t big_page = 0; big_page < big_pages; ++big_page)
    {
        // A word holds the entries of 32 pages, and most of them are empty.
        if (big_page % 32 == 0 && big_entries[big_page / 32] == 0)
        {
            big_page += 31;
            continue;
        }
        const GPUVAddr big_addr = big_page << big_page_bits;
        const EntryType big_entry = GetEntry<true>(big_addr);
        if (big_entry == EntryType::Mapped)
        {
            add(big_addr, static_cast<DAddr>(big_page_table_dev[big_page]) << cpu_page_bits, big_page_size, big_entry, true);
        }
        else if (big_entry == EntryType::Reserved)
        {
            add(big_addr, 0, big_page_size, big_entry, true);
        }
        else if (big_entry == EntryType::SmallPages)
        {
            for (GPUVAddr addr = big_addr; addr < big_addr + big_page_size; addr += page_size)
            {
                const EntryType entry = GetEntry<false>(addr);
                if (entry == EntryType::Mapped)
                {
                    add(addr, static_cast<DAddr>(page_table[PageEntryIndex<false>(addr)]) << cpu_page_bits, page_size, entry, false);
                }
                else if (entry == EntryType::Reserved)
                {
                    add(addr, 0, page_size, entry, false);
                }
            }
        }
    }
    return runs;
}

void MemoryManager::UnmapAll()
{
    for (const Run & run : Runs())
    {
        Unmap(run.gpu_addr, run.size);
    }
}

void MemoryManager::Serialize(Common::StateArchive & ar)
{
    std::vector<Run> runs = Runs();
    ar(runs, sparse_regions);
    if (!ar.IsLoading())
    {
        return;
    }
    has_sparse_regions.store(!sparse_regions.empty(), std::memory_order_release);
    for (const Run & run : runs)
    {
        if (run.gpu_addr >= address_space_size || run.size > address_space_size - run.gpu_addr)
        {
            throw Common::StateError("The state is damaged: wrong GPU mapping");
        }
        if (run.type == EntryType::Mapped)
        {
            Map(run.gpu_addr, run.dev_addr, run.size, run.kind, run.is_big_pages);
        }
        else if (run.is_big_pages)
        {
            BigPageTableOp<EntryType::Reserved>(run.gpu_addr, 0, run.size, PTEKind::INVALID);
        }
        else
        {
            PrepareSmallPageMapping(run.gpu_addr, run.size);
            PageTableOp<EntryType::Reserved>(run.gpu_addr, 0, run.size, PTEKind::INVALID);
        }
    }
}

} // namespace Tegra
