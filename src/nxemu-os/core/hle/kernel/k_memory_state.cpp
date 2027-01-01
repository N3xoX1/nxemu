// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// What a save state keeps of the memory of the game: which physical pages are in use, where they are
// mapped, and the memory blocks. Only the game uses the pool of its pages, so a load gives every page
// the physical address that it had, and page groups, aliases and GPU mappings need no translation.

#include <algorithm>
#include <map>
#include <tuple>

#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_memory_block_manager.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_page_table_base.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "core/save_state/archive.h"

namespace Kernel {

void KPageBitmap::Serialize(Common::StateArchive& ar) {
    ar(m_num_bits);
}

void KPageHeap::Serialize(Common::StateArchive& ar) {
    ar.Expect(m_heap_address.GetValue(), "memory address");
    ar.Expect(m_heap_size, "memory size");
    ar.Expect(m_granule_free_pages.size(), "memory layout");
    ar.Bytes(m_management_data.data(), m_management_data.size() * sizeof(uint64_t));
    for (Block& block : m_blocks) {
        ar(block);
    }
    ar(m_granule_free_pages, m_num_free_granules);
    if (ar.IsLoading()) {
        // The next release pass looks at every free granule again.
        std::ranges::fill(m_granule_release_state, uint8_t{0});
    }
}

void KMemoryManager::Impl::Serialize(Common::StateArchive& ar) {
    ar(m_heap);
    ar.Bytes(m_page_reference_counts.data(), m_page_reference_counts.size() * sizeof(RefCount));
}

void KMemoryManager::Impl::VisitUsedPages(
    const std::function<void(KPhysicalAddress, size_t)>& visit) const {
    const size_t count = m_page_reference_counts.size();
    for (size_t begin = 0; begin < count;) {
        size_t end = begin;
        while (end < count && m_page_reference_counts[end] != 0) {
            ++end;
        }
        if (end != begin) {
            visit(m_heap.GetAddress() + begin * PageSize, end - begin);
        }
        begin = end + 1;
    }
}

void KMemoryManager::SerializePool(SaveState::Archive& ar, Pool pool) {
    const size_t index = static_cast<size_t>(pool);
    // The kernel and the services take their own pages from the system pool.
    if (m_has_optimized_process[index] || pool == Pool::System) {
        ar.Refuse("The game uses a kind of memory that cannot be saved yet");
    }
    KScopedLightLock lk(m_pool_locks[index]);
    for (Impl* manager = this->GetFirstManager(pool, Direction::FromFront); manager != nullptr;
         manager = this->GetNextManager(manager, Direction::FromFront)) {
        if (ar.IsLoading()) {
            // The pages that are free from now on hold data.
            manager->VisitUsedPages([this](KPhysicalAddress address, size_t num_pages) {
                MarkBackingPagesDirty(address, num_pages);
            });
        }
        ar(*manager);
        if (ar.IsLoading()) {
            manager->VisitUsedPages([this](KPhysicalAddress address, size_t num_pages) {
                CommitBackingPages(address, num_pages);
            });
        }
    }
}

void KMemoryManager::VisitUsedPages(
    Pool pool, const std::function<void(KPhysicalAddress, size_t)>& visit) {
    KScopedLightLock lk(m_pool_locks[static_cast<size_t>(pool)]);
    for (Impl* manager = this->GetFirstManager(pool, Direction::FromFront); manager != nullptr;
         manager = this->GetNextManager(manager, Direction::FromFront)) {
        manager->VisitUsedPages(visit);
    }
}

void KMemoryBlock::Serialize(Common::StateArchive& ar) {
    ar(m_device_disable_merge_left_count, m_device_disable_merge_right_count, m_address, m_num_pages,
       m_memory_state, m_ipc_lock_count, m_device_use_count, m_ipc_disable_merge_count, m_permission,
       m_original_permission, m_attribute, m_disable_merge_attribute);
}

void KMemoryBlockManager::Serialize(Common::StateArchive& ar, KMemoryBlockSlabManager* slab_manager) {
    ar.Expect(m_start_address, "address space");
    ar.Expect(m_end_address, "address space");
    size_t count = ar.Count(std::distance(m_memory_block_tree.begin(), m_memory_block_tree.end()));
    if (ar.IsSaving()) {
        for (KMemoryBlock& block : m_memory_block_tree) {
            ar(block);
        }
        return;
    }
    this->Finalize(slab_manager, [](KProcessAddress, uint64_t) {});
    for (; count != 0; --count) {
        KMemoryBlock* const block = slab_manager->Allocate();
        if (block == nullptr) {
            throw Common::StateError("The memory of the state does not fit in the running game");
        }
        ar(*block);
        m_memory_block_tree.insert(*block);
    }
}

void KPageTableBase::StateMapping::Serialize(Common::StateArchive& ar) {
    ar(address, physical_address, num_pages, permission, is_separate_heap);
}

std::vector<KPageTableBase::StateMapping> KPageTableBase::StateMappings(
    const std::function<bool(const KMemoryInfo&)>& is_wanted) {
    std::vector<StateMapping> mappings;
    for (KMemoryBlockManager::const_iterator it = m_memory_block_manager.FindIterator(m_address_space_start);
         it != m_memory_block_manager.end(); ++it) {
        const KMemoryInfo info = it->GetMemoryInfo();
        if (info.GetState() == KMemoryState::Free || !is_wanted(info)) {
            continue;
        }
        const uint32_t permission = static_cast<uint32_t>(ConvertToMemoryPermission(info.GetPermission()));
        const bool is_separate_heap = info.GetState() == KMemoryState::Normal &&
                                      this->IsInAliasRegion(info.GetAddress(), info.GetSize());
        bool is_new = true;
        for (uint64_t address = info.GetAddress(); address != info.GetEndAddress(); address += PageSize) {
            if (!this->IsMapped(address)) {
                is_new = true;
                continue;
            }
            KPhysicalAddress physical_address{};
            m_impl->GetPhysicalAddress(std::addressof(physical_address), address);
            if (!is_new && mappings.back().physical_address + mappings.back().num_pages * PageSize ==
                               physical_address.GetValue()) {
                ++mappings.back().num_pages;
                continue;
            }
            mappings.push_back({address, physical_address.GetValue(), 1, permission, is_separate_heap});
            is_new = false;
        }
    }
    return mappings;
}

bool KPageTableBase::IsMapped(KProcessAddress address) const {
    // The page table gives a physical address for every page, also without a mapping.
    return m_impl->pointers[address.GetValue() / PageSize].PointerType().second !=
           Common::PageType::Unmapped;
}

bool KPageTableBase::IsMappedByOwner(const KMemoryInfo& info) const {
    if (info.GetState() == KMemoryState::Stack) {
        // A mapping never shares a memory block with the one before it.
        const std::map<uint64_t, HostAlignedAlias>::const_iterator next = m_host_aligned_aliases.upper_bound(info.GetAddress());
        return next != m_host_aligned_aliases.begin() &&
               info.GetAddress() < std::prev(next)->first + std::prev(next)->second.size;
    }
    return info.GetState() == KMemoryState::Shared || info.GetState() == KMemoryState::ThreadLocal;
}

void KPageTableBase::UnmapPagesOfOthers() {
    KScopedLightLock lock(m_general_lock);
    const auto is_wanted = [this](const KMemoryInfo& info) { return this->IsMappedByOwner(info); };
    for (const StateMapping& mapping : this->StateMappings(is_wanted)) {
        m_memory->UnmapRegion(*m_impl, mapping.address, mapping.num_pages * PageSize, false);
        if (this->IsHeapPhysicalAddress(mapping.physical_address)) {
            m_kernel.MemoryManager().Close(mapping.physical_address, mapping.num_pages);
        }
    }
    for (const auto& [address, alias] : m_host_aligned_aliases) {
        m_kernel.MemoryManager().Close(alias.block, alias.block_pages);
    }
    m_host_aligned_aliases.clear();
}

// Their pages are not in the pool of the game, so they get others when loading.
void KPageTableBase::SerializeHostAlignedAliases(Common::StateArchive& ar) {
    size_t count = ar.Count(m_host_aligned_aliases.size());
    if (ar.IsLoading()) {
        for (; count != 0; --count) {
            uint64_t address = 0;
            HostAlignedAlias alias{};
            ar(address, alias.src_address, alias.size);
            if (!this->CanContain(address, alias.size, KMemoryState::Stack)) {
                throw Common::StateError("The state is damaged: a stack is in the wrong place");
            }
            alias = this->AllocateHostAlignedAlias(address, alias.src_address, alias.size);
            if (alias.block == 0) {
                throw Common::StateError("The system has no memory left for the stacks of the game");
            }
            m_host_aligned_aliases[address] = alias;
            m_system.DeviceMemory().buffer.ClearBackingRegion(
                alias.block.GetValue() - Core::DramMemoryMap::Base, alias.block_pages * PageSize, 0);
            KPageGroup pages(m_kernel, m_block_info_manager);
            R_ASSERT(pages.AddBlock(alias.stack_phys, alias.size / PageSize));
            KScopedPageTableUpdater updater(this);
            this->RemapPageGroup(updater.GetPageList(), address, alias.size, pages);
        }
    } else {
        for (auto& [address, alias] : m_host_aligned_aliases) {
            uint64_t saved_address = address;
            ar(saved_address, alias.src_address, alias.size);
        }
    }
    for (const auto& [address, alias] : m_host_aligned_aliases) {
        ar.Bytes(m_system.DeviceMemory().GetPointer<void>(alias.stack_phys), alias.size);
    }
}

void KPageTableBase::ExpectRegions(Common::StateArchive& ar) const {
    for (const KProcessAddress start :
         {m_address_space_start, m_heap_region_start, m_alias_region_start, m_stack_region_start,
          m_kernel_map_region_start, m_alias_code_region_start, m_code_region_start}) {
        ar.Expect(start, "its memory is at another address in this run of the emulator");
    }
}

void KPageTableBase::Serialize(SaveState::Archive& ar) {
    KScopedLightLock map_lock(m_map_physical_memory_lock);
    KScopedLightLock lock(m_general_lock);

    ar(m_current_heap_end, m_max_heap_size, m_mapped_physical_memory_size,
       m_mapped_unsafe_physical_memory, m_mapped_insecure_memory, m_mapped_ipc_server_memory);

    const std::vector<StateMapping> current =
        this->StateMappings([this](const KMemoryInfo& info) { return !this->IsMappedByOwner(info); });
    std::vector<StateMapping> saved;
    if (ar.IsSaving()) {
        saved = current;
        const auto is_foreign = [this](const StateMapping& mapping) {
            return this->IsHeapPhysicalAddress(mapping.physical_address) &&
                   m_kernel.MemoryManager().GetPool(KPhysicalAddress{mapping.physical_address}) !=
                       KMemoryManager::GetPool(m_allocate_option);
        };
        if (std::ranges::any_of(saved, is_foreign)) {
            ar.Refuse("The game uses a kind of memory that cannot be saved yet");
        }
    }
    ar(saved);

    if (ar.IsLoading()) {
        // The host maps memory slowly, and most of it stays where it is. Both lists are sorted.
        std::vector<StateMapping> removed;
        std::vector<StateMapping> added;
        std::ranges::set_difference(current, saved, std::back_inserter(removed));
        std::ranges::set_difference(saved, current, std::back_inserter(added));
        for (const StateMapping& mapping : removed) {
            m_memory->UnmapRegion(*m_impl, mapping.address, mapping.num_pages * PageSize,
                                  mapping.is_separate_heap);
        }
        for (const StateMapping& mapping : added) {
            m_memory->MapMemoryRegion(*m_impl, mapping.address, mapping.num_pages * PageSize,
                                      mapping.physical_address,
                                      static_cast<Common::MemoryPermission>(mapping.permission),
                                      mapping.is_separate_heap);
        }
    }
    m_memory_block_manager.Serialize(ar, m_memory_block_slab_manager);
    ar(m_host_physical_blocks);
    this->SerializeHostAlignedAliases(ar);
}

void KPageTableBase::MapLoadedPages(KProcessAddress address, KPhysicalAddress physical_address,
                                    size_t num_pages) {
    KScopedLightLock lock(m_general_lock);
    if (this->IsMapped(address)) {
        throw Common::StateError("The state is damaged: a page is mapped twice");
    }
    const KMemoryPermission permission =
        m_memory_block_manager.FindIterator(address)->GetMemoryInfo().GetPermission();
    R_ASSERT(this->Operate(nullptr, address, num_pages, physical_address, true,
                           {permission, false, false, DisableMergeAttribute::None},
                           OperationType::Map, false));
}

std::vector<std::pair<KPhysicalAddress, size_t>> KPageTableBase::LoadedCode() {
    KScopedLightLock lock(m_general_lock);
    std::vector<std::pair<KPhysicalAddress, size_t>> code;
    for (const StateMapping& mapping :
         this->StateMappings([](const KMemoryInfo& info) { return info.GetState() == KMemoryState::Code; })) {
        code.emplace_back(mapping.physical_address, mapping.num_pages);
    }
    return code;
}

std::vector<KPageTableBase::SharedMapping> KPageTableBase::SharedMappings() {
    KScopedLightLock lock(m_general_lock);
    std::vector<SharedMapping> shared;
    for (const StateMapping& mapping :
         this->StateMappings([](const KMemoryInfo& info) { return info.GetState() == KMemoryState::Shared; })) {
        shared.push_back({mapping.address, mapping.physical_address, mapping.num_pages});
    }
    return shared;
}

void KPageTableBase::FindLoadedPages(KPageGroup& out, KProcessAddress address, size_t num_pages) {
    KScopedLightLock lock(m_general_lock);
    if (R_FAILED(this->MakePageGroup(out, address, num_pages))) {
        throw Common::StateError("The state is damaged: a transfer memory has no pages");
    }
}

} // namespace Kernel
