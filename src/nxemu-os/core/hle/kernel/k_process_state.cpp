// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// What a save state keeps of the process of the game. The process itself, its CPU cores and the native
// code that they made stay when a state is loaded: only what the game changed is replaced.

#include <algorithm>
#include <chrono>
#include <thread>

#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_page_buffer.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "core/hle/kernel/k_shared_memory_info.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/server_manager.h"
#include "core/save_state/archive.h"
#include "core/save_state/origin.h"
#include "module_common/log.h"

namespace Kernel
{

namespace
{

// Forgets the native code made from the modules that the game loaded (NRO). A state may have others, or
// none, at the same address. The code of the game itself is the same in all of its states.
void ForgetModuleCode(KProcess & process)
{
    KMemoryInfo info{};
    Svc::PageInfo page{};
    for (std::uint64_t address = 0; process.GetKPageTable().QueryInfo(&info, &page, address).IsSuccess(); address = info.GetEndAddress())
    {
        if (info.GetState() == KMemoryState::AliasCode)
        {
            for (std::uint32_t core = 0; core < Hardware::EmulatedCoreCount(); ++core)
            {
                if (ICpuCore * const interface = process.GetCpuCore(core))
                {
                    interface->InvalidateCacheRange(info.GetAddress(), info.GetSize());
                }
            }
        }
        if (info.GetEndAddress() <= address)
        {
            break;
        }
    }
}

} // namespace

void KHandleTable::Serialize(SaveState::Archive & ar)
{
    ar.Expect(m_table_size, "number of handles");
    ar(m_free_head_index, m_max_count, m_next_linear_id, m_count);
    for (std::size_t i = 0; i < m_table_size; ++i)
    {
        ar(m_entry_infos[i].linear_id);
        ar.Object(m_objects[i]);
        if (ar.IsLoading() && m_objects[i])
        {
            m_objects[i]->Open();
        }
    }
}

void KThreadLocalPage::Serialize(SaveState::Archive & ar, KernelCore & kernel, KProcess & process)
{
    ar(m_virt_addr, m_is_region_free);
    if (ar.IsLoading())
    {
        m_owner = &process;
        m_kernel = &kernel;
        KPhysicalAddress page = AllocateHostBlock(kernel);
        if (page != 0)
        {
            m_host_block_pages = KMemoryManager::GuestPagesPerHostPage();
        }
        else if (KPageBuffer * const buffer = KPageBuffer::Allocate(kernel))
        {
            page = kernel.System().DeviceMemory().GetPhysicalAddr(buffer);
        }
        else
        {
            throw Common::StateError("The system has no memory left for the threads of the game");
        }
        process.GetKPageTable().GetBase().MapLoadedPages(m_virt_addr, page, 1);
    }
    KPhysicalAddress physical_address{};
    process.GetKPageTable().GetPhysicalAddress(&physical_address, m_virt_addr);
    ar.Bytes(kernel.System().DeviceMemory().GetPointer<void>(physical_address), PageSize);
}

void KTransferMemory::Serialize(SaveState::Archive & ar)
{
    ar.Object(m_owner);
    ar(m_address, m_owner_perm, m_is_mapped);
    std::size_t size = GetSize();
    ar(size);
    if (ar.IsLoading())
    {
        // The state of the memory has the reference of these pages already.
        KPageTableBase & page_table = m_owner->GetKPageTable().GetBase();
        m_page_group.emplace(m_kernel, page_table.GetBlockInfoManager());
        page_table.FindLoadedPages(*m_page_group, m_address, size / PageSize);
        m_owner->Open();
        m_is_initialized = true;
    }
}

void KResourceLimit::Serialize(Common::StateArchive & ar)
{
    ar(m_limit_values, m_current_values, m_current_hints, m_peak_values);
}

void KProcess::ResetToLoad()
{
    // A process ends with its last thread, unless one more is counted. It still is when the last load failed.
    if (!m_is_waiting_for_state)
    {
        m_is_waiting_for_state = true;
        ++m_num_running_threads;
    }

    TerminateThreads();
    FinalizeHandleTable();

    // A worker thread of the kernel and the services close the last references.
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    for (bool has_threads = true; has_threads;)
    {
        {
            KScopedLightLock lock(m_list_lock);
            has_threads = std::any_of(m_thread_list.cbegin(), m_thread_list.cend(), [](const KThread & thread) { return thread.GetThreadType() == ThreadType::User; });
        }
        if (has_threads)
        {
            if (std::chrono::steady_clock::now() > end)
            {
                KScopedLightLock lock(m_list_lock);
                for (const KThread & thread : m_thread_list)
                {
                    if (thread.GetThreadType() == ThreadType::User)
                    {
                        LOG_WARNING(Kernel, "Thread {} does not end: state {}, system call {:#x}, {} references", thread.GetThreadId(), static_cast<int>(thread.GetRawState()), thread.GetSvcId(), thread.GetReferenceCount());
                    }
                }
                throw Common::StateError("A thread of the game does not end");
            }
            // A request that waits in a service keeps its thread.
            std::ranges::for_each(m_kernel.System().Origins().Servers(), &Service::ServerManager::DropClosedRequests);
            std::this_thread::sleep_for(std::chrono::microseconds{200});
        }
    }

    // It is already gone when the last load failed.
    if (m_plr_address != 0)
    {
        R_ASSERT(DeleteThreadLocalRegion(m_plr_address));
        m_plr_address = 0;
    }
    FreeLeftThreadLocalPages();

    for (SharedMemoryInfoList::iterator it = m_shared_memory_list.begin(); it != m_shared_memory_list.end();)
    {
        KSharedMemoryInfo & info = *it;
        it = m_shared_memory_list.erase(it);
        for (bool is_last = false; !is_last;)
        {
            is_last = info.Close();
            info.GetSharedMemory()->Close();
        }
        KSharedMemoryInfo::Free(m_kernel, &info);
    }

    m_pinned_threads = {};
    m_exception_thread = nullptr;
    R_ASSERT(InitializeHandleTable(m_capabilities.GetHandleTableSize()));
}

void KProcess::FreeLeftThreadLocalPages()
{
    for (TLPTree * const tree : {&m_fully_used_tlp_tree, &m_partially_used_tlp_tree})
    {
        while (!tree->empty())
        {
            KThreadLocalPage & page = *tree->begin();
            tree->erase(tree->begin());
            R_ASSERT(page.Finalize());
            KThreadLocalPage::Free(m_kernel, &page);
        }
    }
}

std::vector<std::pair<KPhysicalAddress, std::size_t>> KProcess::MemoryOutsideStates()
{
    std::vector<std::pair<KPhysicalAddress, std::size_t>> pages = m_page_table.GetBase().LoadedCode();
    if (m_system_resource->IsSecureResource())
    {
        pages.push_back(static_cast<KSecureSystemResource *>(m_system_resource)->GetPages());
    }
    return pages;
}

void KProcess::ExpectLayout(Common::StateArchive & ar) const
{
    ar.Expect(m_code_address, "its memory is at another address in this run of the emulator");
    m_page_table.GetBase().ExpectRegions(ar);
}

void KProcess::SerializeMemory(SaveState::Archive & ar)
{
    for (const auto & [address, num_pages] : MemoryOutsideStates())
    {
        ar.Expect(address.GetValue(), "memory layout");
        ar.Expect(num_pages, "memory layout");
    }
    if (ar.IsLoading())
    {
        ForgetModuleCode(*this);
        m_page_table.GetBase().UnmapPagesOfOthers();
    }
    m_kernel.MemoryManager().SerializePool(ar, m_memory_pool);
    m_page_table.GetBase().Serialize(ar);
    if (ar.IsLoading())
    {
        ForgetModuleCode(*this);
    }
}

void KProcess::SerializeSharedMemory(SaveState::Archive & ar)
{
    struct Mapping
    {
        std::uint64_t address;
        std::uint64_t offset;
        std::uint64_t num_pages;

        void Serialize(Common::StateArchive & archive)
        {
            archive(address, offset, num_pages);
        }
    };

    std::size_t count = ar.Count(m_shared_memory_list.size());
    SharedMemoryInfoList::iterator it = m_shared_memory_list.begin();
    for (; count != 0; --count)
    {
        KSharedMemory * memory = nullptr;
        std::size_t references = 0;
        std::vector<Mapping> mappings;
        if (ar.IsSaving())
        {
            memory = it->GetSharedMemory();
            references = it->GetReferenceCount();
            const std::uint64_t start = memory->GetPhysicalAddress().GetValue();
            for (const auto & [address, physical_address, num_pages] : m_page_table.GetBase().SharedMappings())
            {
                if (physical_address.GetValue() >= start && physical_address.GetValue() < start + memory->GetSize())
                {
                    mappings.push_back({address.GetValue(), physical_address.GetValue() - start, num_pages});
                }
            }
            ++it;
        }
        ar.Object(memory);
        ar(references, mappings);
        if (ar.IsLoading() && memory)
        {
            for (; references != 0; --references)
            {
                R_ASSERT(AddSharedMemory(memory, 0, 0));
            }
            for (const Mapping & mapping : mappings)
            {
                if (mapping.offset + mapping.num_pages * PageSize > memory->GetSize())
                {
                    throw Common::StateError("The state is damaged: a shared memory is too small");
                }
                m_page_table.GetBase().MapLoadedPages(mapping.address, memory->GetPhysicalAddress() + mapping.offset, mapping.num_pages);
            }
        }
    }
}

// A thread that runs keeps itself alive, so the game can close its last handle and nothing else names it.
void KProcess::SerializeRunningThreads(SaveState::Archive & ar)
{
    std::vector<KThread *> threads;
    if (ar.IsSaving())
    {
        KScopedLightLock lock(m_list_lock);
        for (KThread & thread : m_thread_list)
        {
            const ThreadState state = thread.GetState();
            if (thread.GetThreadType() == ThreadType::User && (state == ThreadState::Runnable || state == ThreadState::Waiting))
            {
                threads.push_back(&thread);
            }
        }
    }
    threads.resize(ar.Count(threads.size()));
    for (KThread *& thread : threads)
    {
        ar.Object(thread);
    }
}

void KProcess::Serialize(SaveState::Archive & ar)
{
    for (TLPTree * const tree : {&m_fully_used_tlp_tree, &m_partially_used_tlp_tree})
    {
        std::size_t count = ar.Count(std::distance(tree->begin(), tree->end()));
        TLPIterator it = tree->begin();
        for (; count != 0; --count)
        {
            if (ar.IsSaving())
            {
                (it++)->Serialize(ar, m_kernel, *this);
                continue;
            }
            KThreadLocalPage * const page = KThreadLocalPage::Allocate(m_kernel);
            page->Serialize(ar, m_kernel, *this);
            tree->insert(*page);
        }
    }
    SerializeSharedMemory(ar);
    m_handle_table.Serialize(ar);
    for (KThread *& thread : m_pinned_threads)
    {
        ar.Object(thread);
    }
    ar.Object(m_exception_thread);
    SerializeRunningThreads(ar);
    ar(m_plr_address, m_entropy, m_schedule_count, m_cpu_time, m_main_thread_stack_size, m_memory_release_hint);
    ar(m_is_signaled, m_num_process_switches, m_num_thread_switches, m_num_fpu_switches);
    ar(m_num_supervisor_calls, m_num_ipc_messages, m_num_ipc_replies, m_num_ipc_receives);
}

void KProcess::StartLoadedThreads()
{
    KScopedLightLock lock(m_list_lock);
    for (KThread & thread : m_thread_list)
    {
        if (thread.GetThreadType() == ThreadType::User)
        {
            thread.StartLoaded();
        }
    }
}

void KProcess::FinishLoadingThreads()
{
    KScopedLightLock lock(m_list_lock);
    for (KThread & thread : m_thread_list)
    {
        if (thread.GetThreadType() == ThreadType::User)
        {
            thread.FinishLoading();
        }
    }
    --m_num_running_threads;
    m_is_waiting_for_state = false;
}

} // namespace Kernel
