// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/board/nintendo/nx/k_system_control.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "core/hle/kernel/k_shared_memory_info.h"
#include "core/hle/kernel/k_thread_local_page.h"
#include "core/hle/kernel/k_thread_queue.h"
#include "core/hle/kernel/k_worker_task_manager.h"
#include "common/scope_exit.h"
#include "core/guest_write_diag.h"
#include "core/memory.h"
#include <array>
#include <cstdint>
#include <string>
#include "yuzu_common/logging/log.h"
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include "os_settings.h"
#include <random>

extern IModuleSettings * g_settings;

namespace Kernel
{

namespace
{

Result TerminateChildren(KernelCore & kernel, KProcess * process,
                         const KThread * thread_to_not_terminate)
{
    // Request that all children threads terminate.
    {
        KScopedLightLock proc_lk(process->GetListLock());
        KScopedSchedulerLock sl(kernel);

        if (thread_to_not_terminate != nullptr &&
            process->GetPinnedThread(GetCurrentCoreId(kernel)) == thread_to_not_terminate)
        {
            // NOTE: Here Nintendo unpins the current thread instead of the thread_to_not_terminate.
            // This is valid because the only caller which uses non-nullptr as argument uses
            // GetCurrentThreadPointer(), but it's still notable because it seems incorrect at
            // first glance.
            process->UnpinCurrentThread();
        }

        auto & thread_list = process->GetThreadList();
        for (auto it = thread_list.begin(); it != thread_list.end(); ++it)
        {
            if (KThread * thread = std::addressof(*it); thread != thread_to_not_terminate)
            {
                if (thread->GetState() != ThreadState::Terminated)
                {
                    thread->RequestTerminate();
                }
            }
        }
    }

    // Wait for all children threads to terminate.
    while (true)
    {
        // Get the next child.
        KThread * cur_child = nullptr;
        {
            KScopedLightLock proc_lk(process->GetListLock());

            auto & thread_list = process->GetThreadList();
            for (auto it = thread_list.begin(); it != thread_list.end(); ++it)
            {
                if (KThread * thread = std::addressof(*it); thread != thread_to_not_terminate)
                {
                    if (thread->GetState() != ThreadState::Terminated)
                    {
                        if (thread->Open())
                        {
                            cur_child = thread;
                            break;
                        }
                    }
                }
            }
        }

        // If we didn't find any non-terminated children, we're done.
        if (cur_child == nullptr)
        {
            break;
        }

        // Terminate and close the thread.
        SCOPE_EXIT
        {
            cur_child->Close();
        };

        if (const Result terminate_result = cur_child->Terminate();
            ResultTerminationRequested == terminate_result)
        {
            R_THROW(terminate_result);
        }
    }

    R_SUCCEED();
}

class ThreadQueueImplForKProcessEnterUserException final : public KThreadQueue
{
private:
    KThread ** m_exception_thread;

public:
    explicit ThreadQueueImplForKProcessEnterUserException(KernelCore & kernel, KThread ** t) :
        KThreadQueue(kernel), m_exception_thread(t)
    {
    }

    virtual void EndWait(KThread * waiting_thread, Result wait_result) override
    {
        // Set the exception thread.
        *m_exception_thread = waiting_thread;

        // Invoke the base end wait handler.
        KThreadQueue::EndWait(waiting_thread, wait_result);
    }

    virtual void CancelWait(KThread * waiting_thread, Result wait_result,
                            bool cancel_timer_task) override
    {
        // Remove the thread as a waiter on its mutex owner.
        waiting_thread->GetLockOwner()->RemoveWaiter(waiting_thread);

        // Invoke the base cancel wait handler.
        KThreadQueue::CancelWait(waiting_thread, wait_result, cancel_timer_task);
    }
};

void GenerateRandom(std::span<uint64_t> out_random)
{
    std::mt19937 rng(osSettings.rng_seed_enabled ? osSettings.rng_seed : static_cast<uint32_t>(std::time(nullptr)));
    std::uniform_int_distribution<uint64_t> distribution;
    std::generate(out_random.begin(), out_random.end(), [&] { return distribution(rng); });
}

} // namespace

void KProcess::Finalize()
{
    // Delete the process local region.
    this->DeleteThreadLocalRegion(m_plr_address);

    // Get the used memory size.
    const size_t used_memory_size = this->GetUsedNonSystemUserPhysicalMemorySize();

    // Stop CPU cores (and any background AOT compilation workers reading process
    // memory) before finalizing the page table.
    for (std::unique_ptr<ICpuCore, CpuCoreReleaser> & interface : m_cpucore)
    {
        interface.reset();
    }
    m_exclusive_monitor.reset();

    // Finalize the page table.
    m_page_table.Finalize();

    // Finish using our system resource.
    if (m_system_resource)
    {
        if (m_system_resource->IsSecureResource())
        {
            // Finalize optimized memory. If memory wasn't optimized, this is a no-op.
            m_kernel.MemoryManager().FinalizeOptimizedMemory(this->GetId(), m_memory_pool);
        }

        m_system_resource->Close();
        m_system_resource = nullptr;
    }

    // Free all shared memory infos.
    {
        auto it = m_shared_memory_list.begin();
        while (it != m_shared_memory_list.end())
        {
            KSharedMemoryInfo * info = std::addressof(*it);
            KSharedMemory * shmem = info->GetSharedMemory();

            while (!info->Close())
            {
                shmem->Close();
            }
            shmem->Close();

            it = m_shared_memory_list.erase(it);
            KSharedMemoryInfo::Free(m_kernel, info);
        }
    }

    // Our thread local page list must be empty at this point.
    ASSERT(m_partially_used_tlp_tree.empty());
    ASSERT(m_fully_used_tlp_tree.empty());

    // Release memory to the resource limit.
    if (m_resource_limit != nullptr)
    {
        ASSERT(used_memory_size >= m_memory_release_hint);
        m_resource_limit->Release(Svc::LimitableResource::PhysicalMemoryMax, used_memory_size, used_memory_size - m_memory_release_hint);
        m_resource_limit->Close();
    }

    // Perform inherited finalization.
    KSynchronizationObject::Finalize();
}

Result KProcess::Initialize(const Svc::CreateProcessParameter & params, KResourceLimit * res_limit,
                            bool is_real)
{
    // TODO: remove this special case
    if (is_real)
    {
        // Create and clear the process local region.
        R_TRY(this->CreateThreadLocalRegion(std::addressof(m_plr_address)));
        this->GetCoreMemory().ZeroBlock(m_plr_address, Svc::ThreadLocalRegionSize);
    }

    // Copy in the name from parameters.
    static_assert(sizeof(params.name) < sizeof(m_name));
    std::memcpy(m_name.data(), params.name.data(), sizeof(params.name));
    m_name[sizeof(params.name)] = 0;

    // Set misc fields.
    m_state = State::Created;
    m_main_thread_stack_size = 0;
    m_used_kernel_memory_size = 0;
    m_ideal_core_id = 0;
    m_flags = params.flags;
    m_version = params.version;
    m_program_id = params.program_id;
    m_code_address = params.code_address;
    m_code_size = params.code_num_pages * PageSize;
    m_is_application = True(params.flags & Svc::CreateProcessFlag::IsApplication);

    // Set thread fields.
    for (size_t i = 0; i < Hardware::NUM_CPU_CORES; i++)
    {
        m_running_threads[i] = nullptr;
        m_pinned_threads[i] = nullptr;
        m_running_thread_idle_counts[i] = 0;
        m_running_thread_switch_counts[i] = 0;
    }

    // Set max memory based on address space type.
    switch ((params.flags & Svc::CreateProcessFlag::AddressSpaceMask))
    {
    case Svc::CreateProcessFlag::AddressSpace32Bit:
    case Svc::CreateProcessFlag::AddressSpace64BitDeprecated:
    case Svc::CreateProcessFlag::AddressSpace64Bit:
        m_max_process_memory = m_page_table.GetHeapRegionSize();
        break;
    case Svc::CreateProcessFlag::AddressSpace32BitWithoutAlias:
        m_max_process_memory = m_page_table.GetHeapRegionSize() + m_page_table.GetAliasRegionSize();
        break;
    default:
        UNREACHABLE();
    }

    // Generate random entropy.
    GenerateRandom(m_entropy);

    // Clear remaining fields.
    m_num_running_threads = 0;
    m_num_process_switches = 0;
    m_num_thread_switches = 0;
    m_num_fpu_switches = 0;
    m_num_supervisor_calls = 0;
    m_num_ipc_messages = 0;

    m_is_signaled = false;
    m_exception_thread = nullptr;
    m_is_suspended = false;
    m_memory_release_hint = 0;
    m_schedule_count.store(0, std::memory_order_relaxed);
    m_is_handle_table_initialized = false;

    // Open a reference to our resource limit.
    m_resource_limit = res_limit;
    m_resource_limit->Open();

    // We're initialized!
    m_is_initialized = true;

    R_SUCCEED();
}

Result KProcess::Initialize(const Svc::CreateProcessParameter & params, const KPageGroup & pg,
                            std::span<const uint32_t> caps, KResourceLimit * res_limit,
                            KMemoryManager::Pool pool, bool immortal)
{
    ASSERT(res_limit != nullptr);
    ASSERT((params.code_num_pages * PageSize) / PageSize ==
           static_cast<size_t>(params.code_num_pages));

    // Set members.
    m_memory_pool = pool;
    m_is_default_application_system_resource = false;
    m_is_immortal = immortal;

    // Setup our system resource.
    if (const size_t system_resource_num_pages = params.system_resource_num_pages;
        system_resource_num_pages != 0)
    {
        // Create a secure system resource.
        KSecureSystemResource * secure_resource = KSecureSystemResource::Create(m_kernel);
        R_UNLESS(secure_resource != nullptr, ResultOutOfResource);

        ON_RESULT_FAILURE
        {
            secure_resource->Close();
        };

        // Initialize the secure resource.
        R_TRY(secure_resource->Initialize(system_resource_num_pages * PageSize, res_limit,
                                          m_memory_pool));

        // Set our system resource.
        m_system_resource = secure_resource;
    }
    else
    {
        // Use the system-wide system resource.
        const bool is_app = True(params.flags & Svc::CreateProcessFlag::IsApplication);
        m_system_resource = std::addressof(is_app ? m_kernel.GetAppSystemResource()
                                                  : m_kernel.GetSystemSystemResource());

        m_is_default_application_system_resource = is_app;

        // Open reference to the system resource.
        m_system_resource->Open();
    }

    // Ensure we clean up our secure resource, if we fail.
    ON_RESULT_FAILURE
    {
        m_system_resource->Close();
        m_system_resource = nullptr;
    };

    // Setup page table.
    {
        const auto as_type = params.flags & Svc::CreateProcessFlag::AddressSpaceMask;
        const bool enable_aslr = True(params.flags & Svc::CreateProcessFlag::EnableAslr);
        const bool enable_das_merge =
            False(params.flags & Svc::CreateProcessFlag::DisableDeviceAddressSpaceMerge);
        R_TRY(m_page_table.Initialize(as_type, enable_aslr, enable_das_merge, !enable_aslr, pool,
                                      params.code_address, params.code_num_pages * PageSize,
                                      m_system_resource, res_limit, m_memory, 0));
    }
    ON_RESULT_FAILURE_2
    {
        m_page_table.Finalize();
    };

    // Ensure our memory is initialized.
    m_memory.SetCurrentPageTable(*this);
    m_memory.SetGPUDirtyManagers(m_kernel.System().GetGPUDirtyMemoryManager());

    // Ensure we can insert the code region.
    R_UNLESS(m_page_table.CanContain(params.code_address, params.code_num_pages * PageSize,
                                     KMemoryState::Code),
             ResultInvalidMemoryRegion);

    // Map the code region.
    R_TRY(m_page_table.MapPageGroup(params.code_address, pg, KMemoryState::Code,
                                    KMemoryPermission::KernelRead));

    // Initialize capabilities.
    R_TRY(m_capabilities.InitializeForKip(caps, std::addressof(m_page_table)));

    // Initialize the process id.
    m_process_id = m_kernel.CreateNewUserProcessID();
    ASSERT(InitialProcessIdMin <= m_process_id);
    ASSERT(m_process_id <= InitialProcessIdMax);

    // Initialize the rest of the process.
    R_TRY(this->Initialize(params, res_limit, true));

    // We succeeded!
    R_SUCCEED();
}

Result KProcess::Initialize(const Svc::CreateProcessParameter & params,
                            std::span<const uint32_t> user_caps, KResourceLimit * res_limit,
                            KMemoryManager::Pool pool, KProcessAddress aslr_space_start)
{
    ASSERT(res_limit != nullptr);

    // Set members.
    m_memory_pool = pool;
    m_is_default_application_system_resource = false;
    m_is_immortal = false;

    // Get the memory sizes.
    const size_t code_num_pages = params.code_num_pages;
    const size_t system_resource_num_pages = params.system_resource_num_pages;
    const size_t code_size = code_num_pages * PageSize;
    const size_t system_resource_size = system_resource_num_pages * PageSize;

    // Reserve memory for our code resource.
    KScopedResourceReservation memory_reservation(
        res_limit, Svc::LimitableResource::PhysicalMemoryMax, code_size);
    R_UNLESS(memory_reservation.Succeeded(), ResultLimitReached);

    // Setup our system resource.
    if (system_resource_num_pages != 0)
    {
        // Create a secure system resource.
        KSecureSystemResource * secure_resource = KSecureSystemResource::Create(m_kernel);
        R_UNLESS(secure_resource != nullptr, ResultOutOfResource);

        ON_RESULT_FAILURE
        {
            secure_resource->Close();
        };

        // Initialize the secure resource.
        R_TRY(secure_resource->Initialize(system_resource_size, res_limit, m_memory_pool));

        // Set our system resource.
        m_system_resource = secure_resource;
    }
    else
    {
        // Use the system-wide system resource.
        const bool is_app = True(params.flags & Svc::CreateProcessFlag::IsApplication);
        m_system_resource = std::addressof(is_app ? m_kernel.GetAppSystemResource()
                                                  : m_kernel.GetSystemSystemResource());

        m_is_default_application_system_resource = is_app;

        // Open reference to the system resource.
        m_system_resource->Open();
    }

    // Ensure we clean up our secure resource, if we fail.
    ON_RESULT_FAILURE
    {
        m_system_resource->Close();
        m_system_resource = nullptr;
    };

    // Setup page table.
    {
        const auto as_type = params.flags & Svc::CreateProcessFlag::AddressSpaceMask;
        const bool enable_aslr = True(params.flags & Svc::CreateProcessFlag::EnableAslr);
        const bool enable_das_merge =
            False(params.flags & Svc::CreateProcessFlag::DisableDeviceAddressSpaceMerge);
        R_TRY(m_page_table.Initialize(as_type, enable_aslr, enable_das_merge, !enable_aslr, pool,
                                      params.code_address, code_size, m_system_resource, res_limit,
                                      m_memory, aslr_space_start));
    }
    ON_RESULT_FAILURE_2
    {
        m_page_table.Finalize();
    };

    // Ensure our memory is initialized.
    m_memory.SetCurrentPageTable(*this);
    m_memory.SetGPUDirtyManagers(m_kernel.System().GetGPUDirtyMemoryManager());

    // Ensure we can insert the code region.
    R_UNLESS(m_page_table.CanContain(params.code_address, code_size, KMemoryState::Code),
             ResultInvalidMemoryRegion);

    // Map the code region.
    R_TRY(m_page_table.MapPages(params.code_address, code_num_pages, KMemoryState::Code,
                                KMemoryPermission::KernelRead | KMemoryPermission::NotMapped));

    // Initialize capabilities.
    R_TRY(m_capabilities.InitializeForUser(user_caps, std::addressof(m_page_table)));

    // Initialize the process id.
    m_process_id = m_kernel.CreateNewUserProcessID();
    ASSERT(ProcessIdMin <= m_process_id);
    ASSERT(m_process_id <= ProcessIdMax);

    // If we should optimize memory allocations, do so.
    if (m_system_resource->IsSecureResource() &&
        True(params.flags & Svc::CreateProcessFlag::OptimizeMemoryAllocation))
    {
        R_TRY(m_kernel.MemoryManager().InitializeOptimizedMemory(m_process_id, pool));
    }

    // Initialize the rest of the process.
    R_TRY(this->Initialize(params, res_limit, true));

    // We succeeded, so commit our memory reservation.
    memory_reservation.Commit();
    R_SUCCEED();
}

void KProcess::DoWorkerTaskImpl()
{
    // Terminate child threads.
    TerminateChildren(m_kernel, this, nullptr);

    // Finalize the handle table, if we're not immortal.
    if (!m_is_immortal && m_is_handle_table_initialized)
    {
        this->FinalizeHandleTable();
    }

    // Finish termination.
    this->FinishTermination();
}

Result KProcess::StartTermination()
{
    // Finalize the handle table when we're done, if the process isn't immortal.
    SCOPE_EXIT
    {
        if (!m_is_immortal)
        {
            this->FinalizeHandleTable();
        }
    };

    // Terminate child threads other than the current one.
    R_RETURN(TerminateChildren(m_kernel, this, GetCurrentThreadPointer(m_kernel)));
}

void KProcess::FinishTermination()
{
    // Only allow termination to occur if the process isn't immortal.
    if (!m_is_immortal)
    {
        // Release resource limit hint.
        if (m_resource_limit != nullptr)
        {
            m_memory_release_hint = this->GetUsedNonSystemUserPhysicalMemorySize();
            m_resource_limit->Release(Svc::LimitableResource::PhysicalMemoryMax, 0,
                                      m_memory_release_hint);
        }

        // Change state.
        {
            KScopedSchedulerLock sl(m_kernel);
            this->ChangeState(State::Terminated);
        }

        // Close.
        this->Close();
    }
}

void KProcess::Exit()
{
    // Determine whether we need to start terminating
    bool needs_terminate = false;
    {
        KScopedLightLock lk(m_state_lock);
        KScopedSchedulerLock sl(m_kernel);

        ASSERT(m_state != State::Created);
        ASSERT(m_state != State::CreatedAttached);
        ASSERT(m_state != State::Crashed);
        ASSERT(m_state != State::Terminated);
        if (m_state == State::Running || m_state == State::RunningAttached ||
            m_state == State::DebugBreak)
        {
            this->ChangeState(State::Terminating);
            needs_terminate = true;
        }
    }

    // If we need to start termination, do so.
    if (needs_terminate)
    {
        this->StartTermination();

        // Register the process as a work task.
        m_kernel.WorkerTaskManager().AddTask(m_kernel, KWorkerTaskManager::WorkerType::Exit, this);
    }

    // Exit the current thread.
    GetCurrentThread(m_kernel).Exit();
}

Result KProcess::Terminate()
{
    // Determine whether we need to start terminating.
    bool needs_terminate = false;
    {
        KScopedLightLock lk(m_state_lock);

        // Check whether we're allowed to terminate.
        R_UNLESS(m_state != State::Created, ResultInvalidState);
        R_UNLESS(m_state != State::CreatedAttached, ResultInvalidState);

        KScopedSchedulerLock sl(m_kernel);

        if (m_state == State::Running || m_state == State::RunningAttached ||
            m_state == State::Crashed || m_state == State::DebugBreak)
        {
            this->ChangeState(State::Terminating);
            needs_terminate = true;
        }
    }

    // If we need to terminate, do so.
    if (needs_terminate)
    {
        // Start termination.
        if (R_SUCCEEDED(this->StartTermination()))
        {
            // Finish termination.
            this->FinishTermination();
        }
        else
        {
            // Register the process as a work task.
            m_kernel.WorkerTaskManager().AddTask(m_kernel, KWorkerTaskManager::WorkerType::Exit,
                                                 this);
        }
    }

    R_SUCCEED();
}

Result KProcess::AddSharedMemory(KSharedMemory * shmem, KProcessAddress address, size_t size)
{
    // Lock ourselves, to prevent concurrent access.
    KScopedLightLock lk(m_state_lock);

    // Try to find an existing info for the memory.
    KSharedMemoryInfo * info = nullptr;
    for (auto it = m_shared_memory_list.begin(); it != m_shared_memory_list.end(); ++it)
    {
        if (it->GetSharedMemory() == shmem)
        {
            info = std::addressof(*it);
            break;
        }
    }

    // If we didn't find an info, create one.
    if (info == nullptr)
    {
        // Allocate a new info.
        info = KSharedMemoryInfo::Allocate(m_kernel);
        R_UNLESS(info != nullptr, ResultOutOfResource);

        // Initialize the info and add it to our list.
        info->Initialize(shmem);
        m_shared_memory_list.push_back(*info);
    }

    // Open a reference to the shared memory and its info.
    shmem->Open();
    info->Open();

    R_SUCCEED();
}

void KProcess::RemoveSharedMemory(KSharedMemory * shmem, KProcessAddress address, size_t size)
{
    // Lock ourselves, to prevent concurrent access.
    KScopedLightLock lk(m_state_lock);

    // Find an existing info for the memory.
    KSharedMemoryInfo * info = nullptr;
    auto it = m_shared_memory_list.begin();
    for (; it != m_shared_memory_list.end(); ++it)
    {
        if (it->GetSharedMemory() == shmem)
        {
            info = std::addressof(*it);
            break;
        }
    }
    ASSERT(info != nullptr);

    // Close a reference to the info and its memory.
    if (info->Close())
    {
        m_shared_memory_list.erase(it);
        KSharedMemoryInfo::Free(m_kernel, info);
    }

    shmem->Close();
}

Result KProcess::CreateThreadLocalRegion(KProcessAddress * out)
{
    KThreadLocalPage * tlp = nullptr;
    KProcessAddress tlr = 0;

    // See if we can get a region from a partially used TLP.
    {
        KScopedSchedulerLock sl(m_kernel);

        if (auto it = m_partially_used_tlp_tree.begin(); it != m_partially_used_tlp_tree.end())
        {
            tlr = it->Reserve();
            ASSERT(tlr != 0);

            if (it->IsAllUsed())
            {
                tlp = std::addressof(*it);
                m_partially_used_tlp_tree.erase(it);
                m_fully_used_tlp_tree.insert(*tlp);
            }

            *out = tlr;
            R_SUCCEED();
        }
    }

    // Allocate a new page.
    tlp = KThreadLocalPage::Allocate(m_kernel);
    R_UNLESS(tlp != nullptr, ResultOutOfMemory);
    ON_RESULT_FAILURE
    {
        KThreadLocalPage::Free(m_kernel, tlp);
    };

    // Initialize the new page.
    R_TRY(tlp->Initialize(m_kernel, this));

    // Reserve a TLR.
    tlr = tlp->Reserve();
    ASSERT(tlr != 0);

    // Insert into our tree.
    {
        KScopedSchedulerLock sl(m_kernel);
        if (tlp->IsAllUsed())
        {
            m_fully_used_tlp_tree.insert(*tlp);
        }
        else
        {
            m_partially_used_tlp_tree.insert(*tlp);
        }
    }

    // We succeeded!
    *out = tlr;
    R_SUCCEED();
}

Result KProcess::DeleteThreadLocalRegion(KProcessAddress addr)
{
    KThreadLocalPage * page_to_free = nullptr;

    // Release the region.
    {
        KScopedSchedulerLock sl(m_kernel);

        // Try to find the page in the partially used list.
        auto it = m_partially_used_tlp_tree.find_key(Common::AlignDown(addr.GetValue(), PageSize));
        if (it == m_partially_used_tlp_tree.end())
        {
            // If we don't find it, it has to be in the fully used list.
            it = m_fully_used_tlp_tree.find_key(Common::AlignDown(addr.GetValue(), PageSize));
            R_UNLESS(it != m_fully_used_tlp_tree.end(), ResultInvalidAddress);

            // Release the region.
            it->Release(addr);

            // Move the page out of the fully used list.
            KThreadLocalPage * tlp = std::addressof(*it);
            m_fully_used_tlp_tree.erase(it);
            if (tlp->IsAllFree())
            {
                page_to_free = tlp;
            }
            else
            {
                m_partially_used_tlp_tree.insert(*tlp);
            }
        }
        else
        {
            // Release the region.
            it->Release(addr);

            // Handle the all-free case.
            KThreadLocalPage * tlp = std::addressof(*it);
            if (tlp->IsAllFree())
            {
                m_partially_used_tlp_tree.erase(it);
                page_to_free = tlp;
            }
        }
    }

    // If we should free the page it was in, do so.
    if (page_to_free != nullptr)
    {
        page_to_free->Finalize();

        KThreadLocalPage::Free(m_kernel, page_to_free);
    }

    R_SUCCEED();
}

bool KProcess::ReserveResource(Svc::LimitableResource which, int64_t value)
{
    if (KResourceLimit * rl = this->GetResourceLimit(); rl != nullptr)
    {
        return rl->Reserve(which, value);
    }
    else
    {
        return true;
    }
}

bool KProcess::ReserveResource(Svc::LimitableResource which, int64_t value, int64_t timeout)
{
    if (KResourceLimit * rl = this->GetResourceLimit(); rl != nullptr)
    {
        return rl->Reserve(which, value, timeout);
    }
    else
    {
        return true;
    }
}

void KProcess::ReleaseResource(Svc::LimitableResource which, int64_t value)
{
    if (KResourceLimit * rl = this->GetResourceLimit(); rl != nullptr)
    {
        rl->Release(which, value);
    }
}

void KProcess::ReleaseResource(Svc::LimitableResource which, int64_t value, int64_t hint)
{
    if (KResourceLimit * rl = this->GetResourceLimit(); rl != nullptr)
    {
        rl->Release(which, value, hint);
    }
}

void KProcess::IncrementRunningThreadCount()
{
    ASSERT(m_num_running_threads.load() >= 0);

    ++m_num_running_threads;
}

void KProcess::DecrementRunningThreadCount()
{
    ASSERT(m_num_running_threads.load() > 0);

    if (const auto prev = m_num_running_threads--; prev == 1)
    {
        this->Terminate();
    }
}

bool KProcess::EnterUserException()
{
    // Get the current thread.
    KThread * cur_thread = GetCurrentThreadPointer(m_kernel);
    ASSERT(this == cur_thread->GetOwnerKProcess());

    // Check that we haven't already claimed the exception thread.
    if (m_exception_thread == cur_thread)
    {
        return false;
    }

    // Create the wait queue we'll be using.
    ThreadQueueImplForKProcessEnterUserException wait_queue(m_kernel,
                                                            std::addressof(m_exception_thread));

    // Claim the exception thread.
    {
        // Lock the scheduler.
        KScopedSchedulerLock sl(m_kernel);

        // Check that we're not terminating.
        if (cur_thread->IsTerminationRequested())
        {
            return false;
        }

        // If we don't have an exception thread, we can just claim it directly.
        if (m_exception_thread == nullptr)
        {
            m_exception_thread = cur_thread;
            KScheduler::SetSchedulerUpdateNeeded(m_kernel);
            return true;
        }

        // Otherwise, we need to wait until we don't have an exception thread.

        // Add the current thread as a waiter on the current exception thread.
        cur_thread->SetKernelAddressKey(
            reinterpret_cast<uintptr_t>(std::addressof(m_exception_thread)) | 1);
        m_exception_thread->AddWaiter(cur_thread);

        // Wait to claim the exception thread.
        cur_thread->BeginWait(std::addressof(wait_queue));
    }

    // If our wait didn't end due to thread termination, we succeeded.
    return ResultTerminationRequested != cur_thread->GetWaitResult();
}

bool KProcess::LeaveUserException()
{
    return this->ReleaseUserException(GetCurrentThreadPointer(m_kernel));
}

bool KProcess::ReleaseUserException(KThread * thread)
{
    KScopedSchedulerLock sl(m_kernel);

    if (m_exception_thread == thread)
    {
        m_exception_thread = nullptr;

        // Remove waiter thread.
        bool has_waiters;
        if (KThread * next = thread->RemoveKernelWaiterByKey(
                std::addressof(has_waiters),
                reinterpret_cast<uintptr_t>(std::addressof(m_exception_thread)) | 1);
            next != nullptr)
        {
            next->EndWait(ResultSuccess);
        }

        KScheduler::SetSchedulerUpdateNeeded(m_kernel);

        return true;
    }
    else
    {
        return false;
    }
}

void KProcess::RegisterThread(KThread * thread)
{
    KScopedLightLock lk(m_list_lock);

    m_thread_list.push_back(*thread);
    // Under the list lock, so this cannot race with SetCheatCodeStopped(false)
    if (m_cheat_code_stopped)
    {
        thread->RequestSuspend(SuspendType::CheatCode);
    }
}

void KProcess::SetCheatCodeStopped(bool stopped)
{
    KScopedLightLock lk(m_list_lock);

    m_cheat_code_stopped = stopped;
    for (KThread & thread : m_thread_list)
    {
        if (stopped)
        {
            thread.RequestSuspend(SuspendType::CheatCode);
        }
        else
        {
            thread.Resume(SuspendType::CheatCode);
        }
    }
}

void KProcess::UnregisterThread(KThread * thread)
{
    KScopedLightLock lk(m_list_lock);

    m_thread_list.erase(m_thread_list.iterator_to(*thread));
}

size_t KProcess::GetUsedUserPhysicalMemorySize() const
{
    const size_t norm_size = m_page_table.GetNormalMemorySize();
    const size_t other_size = m_code_size + m_main_thread_stack_size;
    const size_t sec_size = this->GetRequiredSecureMemorySizeNonDefault();

    return norm_size + other_size + sec_size;
}

size_t KProcess::GetTotalUserPhysicalMemorySize() const
{
    // Get the amount of free and used size.
    const size_t free_size =
        m_resource_limit->GetFreeValue(Svc::LimitableResource::PhysicalMemoryMax);
    const size_t max_size = m_max_process_memory;

    // Determine used size.
    // NOTE: This does *not* check this->IsDefaultApplicationSystemResource(), unlike
    // GetUsedUserPhysicalMemorySize().
    const size_t norm_size = m_page_table.GetNormalMemorySize();
    const size_t other_size = m_code_size + m_main_thread_stack_size;
    const size_t sec_size = this->GetRequiredSecureMemorySize();
    const size_t used_size = norm_size + other_size + sec_size;

    // NOTE: These function calls will recalculate, introducing a race...it is unclear why Nintendo
    // does it this way.
    if (used_size + free_size > max_size)
    {
        return max_size;
    }
    else
    {
        return free_size + this->GetUsedUserPhysicalMemorySize();
    }
}

size_t KProcess::GetUsedNonSystemUserPhysicalMemorySize() const
{
    const size_t norm_size = m_page_table.GetNormalMemorySize();
    const size_t other_size = m_code_size + m_main_thread_stack_size;

    return norm_size + other_size;
}

size_t KProcess::GetTotalNonSystemUserPhysicalMemorySize() const
{
    // Get the amount of free and used size.
    const size_t free_size =
        m_resource_limit->GetFreeValue(Svc::LimitableResource::PhysicalMemoryMax);
    const size_t max_size = m_max_process_memory;

    // Determine used size.
    // NOTE: This does *not* check this->IsDefaultApplicationSystemResource(), unlike
    // GetUsedUserPhysicalMemorySize().
    const size_t norm_size = m_page_table.GetNormalMemorySize();
    const size_t other_size = m_code_size + m_main_thread_stack_size;
    const size_t sec_size = this->GetRequiredSecureMemorySize();
    const size_t used_size = norm_size + other_size + sec_size;

    // NOTE: These function calls will recalculate, introducing a race...it is unclear why Nintendo
    // does it this way.
    if (used_size + free_size > max_size)
    {
        return max_size - this->GetRequiredSecureMemorySizeNonDefault();
    }
    else
    {
        return free_size + this->GetUsedNonSystemUserPhysicalMemorySize();
    }
}

Result KProcess::Run(int32_t priority, size_t stack_size)
{
    // Lock ourselves, to prevent concurrent access.
    KScopedLightLock lk(m_state_lock);

    // Validate that we're in a state where we can initialize.
    const auto state = m_state;
    R_UNLESS(state == State::Created || state == State::CreatedAttached, ResultInvalidState);

    // Place a tentative reservation of a thread for this process.
    KScopedResourceReservation thread_reservation(this, Svc::LimitableResource::ThreadCountMax);
    R_UNLESS(thread_reservation.Succeeded(), ResultLimitReached);

    // Ensure that we haven't already allocated stack.
    ASSERT(m_main_thread_stack_size == 0);

    // Ensure that we're allocating a valid stack.
    stack_size = Common::AlignUp(stack_size, PageSize);
    R_UNLESS(stack_size + m_code_size <= m_max_process_memory, ResultOutOfMemory);
    R_UNLESS(stack_size + m_code_size >= m_code_size, ResultOutOfMemory);

    // Place a tentative reservation of memory for our new stack.
    KScopedResourceReservation mem_reservation(this, Svc::LimitableResource::PhysicalMemoryMax,
                                               stack_size);
    R_UNLESS(mem_reservation.Succeeded(), ResultLimitReached);

    // Allocate and map our stack.
    KProcessAddress stack_top = 0;
    if (stack_size)
    {
        KProcessAddress stack_bottom;
        R_TRY(m_page_table.MapPages(std::addressof(stack_bottom), stack_size / PageSize,
                                    KMemoryState::Stack, KMemoryPermission::UserReadWrite));

        stack_top = stack_bottom + stack_size;
        m_main_thread_stack_size = stack_size;
    }

    // Ensure our stack is safe to clean up on exit.
    ON_RESULT_FAILURE
    {
        if (m_main_thread_stack_size)
        {
            ASSERT(R_SUCCEEDED(m_page_table.UnmapPages(stack_top - m_main_thread_stack_size,
                                                       m_main_thread_stack_size / PageSize,
                                                       KMemoryState::Stack)));
            m_main_thread_stack_size = 0;
        }
    };

    // Set our maximum heap size.
    R_TRY(m_page_table.SetMaxHeapSize(m_max_process_memory -
                                      (m_main_thread_stack_size + m_code_size)));

    // Initialize our handle table.
    R_TRY(this->InitializeHandleTable(m_capabilities.GetHandleTableSize()));
    ON_RESULT_FAILURE_2
    {
        this->FinalizeHandleTable();
    };

    // Create a new thread for the process.
    KThread * main_thread = KThread::Create(m_kernel);
    R_UNLESS(main_thread != nullptr, ResultOutOfResource);
    SCOPE_EXIT
    {
        main_thread->Close();
    };

    // Initialize the thread.
    R_TRY(KThread::InitializeUserThread(m_kernel.System(), main_thread, this->GetEntryPoint(), 0,
                                        stack_top, priority, m_ideal_core_id, this));

    // Register the thread, and commit our reservation.
    KThread::Register(m_kernel, main_thread);
    thread_reservation.Commit();

    // Add the thread to our handle table.
    Handle thread_handle;
    R_TRY(m_handle_table.Add(std::addressof(thread_handle), main_thread));

    // Set the thread arguments.
    main_thread->GetContext().r[0] = 0;
    main_thread->GetContext().r[1] = thread_handle;

    // FW 22.0.0+ stores the current thread handle in the thread-local region.
    this->GetMemory().Write32(main_thread->GetTlsAddress().GetValue() + 0x110, thread_handle);

    // Update our state.
    this->ChangeState((state == State::Created) ? State::Running : State::RunningAttached);
    ON_RESULT_FAILURE_2
    {
        this->ChangeState(state);
    };

    // Suspend for debug, if we should.
    if (m_kernel.System().DebuggerEnabled())
    {
        main_thread->RequestSuspend(SuspendType::Debug);
    }

    // Run our thread.
    R_TRY(main_thread->Run());

    // Open a reference to represent that we're running.
    this->Open();

    // We succeeded! Commit our memory reservation.
    mem_reservation.Commit();

    R_SUCCEED();
}

Result KProcess::Reset()
{
    // Lock the process and the scheduler.
    KScopedLightLock lk(m_state_lock);
    KScopedSchedulerLock sl(m_kernel);

    // Validate that we're in a state that we can reset.
    R_UNLESS(m_state != State::Terminated, ResultInvalidState);
    R_UNLESS(m_is_signaled, ResultInvalidState);

    // Clear signaled.
    m_is_signaled = false;
    R_SUCCEED();
}

bool KProcess::IsTerminatingOrTerminated()
{
    const KScopedLightLock lock(m_state_lock);
    return m_state == State::Terminating || m_state == State::Terminated;
}

Result KProcess::SetActivity(Svc::ProcessActivity activity)
{
    // Lock ourselves and the scheduler.
    KScopedLightLock lk(m_state_lock);
    KScopedLightLock list_lk(m_list_lock);
    KScopedSchedulerLock sl(m_kernel);

    // Validate our state.
    R_UNLESS(m_state != State::Terminating, ResultInvalidState);
    R_UNLESS(m_state != State::Terminated, ResultInvalidState);

    // Either pause or resume.
    if (activity == Svc::ProcessActivity::Paused)
    {
        // Verify that we're not suspended.
        R_UNLESS(!m_is_suspended, ResultInvalidState);

        // Suspend all threads.
        auto end = this->GetThreadList().end();
        for (auto it = this->GetThreadList().begin(); it != end; ++it)
        {
            it->RequestSuspend(SuspendType::Process);
        }

        // Set ourselves as suspended.
        this->SetSuspended(true);
    }
    else
    {
        ASSERT(activity == Svc::ProcessActivity::Runnable);

        // Verify that we're suspended.
        R_UNLESS(m_is_suspended, ResultInvalidState);

        // Resume all threads.
        auto end = this->GetThreadList().end();
        for (auto it = this->GetThreadList().begin(); it != end; ++it)
        {
            it->Resume(SuspendType::Process);
        }

        // Set ourselves as resumed.
        this->SetSuspended(false);
    }

    R_SUCCEED();
}

void KProcess::PinCurrentThread()
{
    ASSERT(KScheduler::IsSchedulerLockedByCurrentThread(m_kernel));

    // Get the current thread.
    const int32_t core_id = GetCurrentCoreId(m_kernel);
    KThread * cur_thread = GetCurrentThreadPointer(m_kernel);

    // If the thread isn't terminated, pin it.
    if (!cur_thread->IsTerminationRequested())
    {
        // Pin it.
        this->PinThread(core_id, cur_thread);
        cur_thread->Pin(core_id);

        // An update is needed.
        KScheduler::SetSchedulerUpdateNeeded(m_kernel);
    }
}

void KProcess::UnpinCurrentThread()
{
    ASSERT(KScheduler::IsSchedulerLockedByCurrentThread(m_kernel));

    // Get the current thread.
    const int32_t core_id = GetCurrentCoreId(m_kernel);
    KThread * cur_thread = GetCurrentThreadPointer(m_kernel);

    // Unpin it.
    cur_thread->Unpin();
    this->UnpinThread(core_id, cur_thread);

    // An update is needed.
    KScheduler::SetSchedulerUpdateNeeded(m_kernel);
}

void KProcess::UnpinThread(KThread * thread)
{
    ASSERT(KScheduler::IsSchedulerLockedByCurrentThread(m_kernel));

    // Get the thread's core id.
    const auto core_id = thread->GetActiveCore();

    // Unpin it.
    this->UnpinThread(core_id, thread);
    thread->Unpin();

    // An update is needed.
    KScheduler::SetSchedulerUpdateNeeded(m_kernel);
}

Result KProcess::GetThreadList(int32_t * out_num_threads, KProcessAddress out_thread_ids, int32_t max_out_count)
{
    auto & memory = this->GetCoreMemory();

    // Lock the list.
    KScopedLightLock lk(m_list_lock);

    // Iterate over the list.
    int32_t count = 0;
    auto end = this->GetThreadList().end();
    for (auto it = this->GetThreadList().begin(); it != end; ++it)
    {
        // If we're within array bounds, write the id.
        if (count < max_out_count)
        {
            // Get the thread id.
            KThread * thread = std::addressof(*it);
            const uint64_t id = thread->GetId();

            // Copy the id to userland.
            memory.Write64(out_thread_ids.GetValue() + count * sizeof(uint64_t), id);
        }

        // Increment the count.
        ++count;
    }

    // We successfully iterated the list.
    *out_num_threads = count;
    R_SUCCEED();
}

void KProcess::Switch(KProcess * cur_process, KProcess * next_process)
{
}

KProcess::KProcess(KernelCore & kernel) :
    KAutoObjectWithSlabHeapAndContainer(kernel),
    m_page_table{kernel},
    m_state_lock{kernel},
    m_list_lock{kernel},
    m_cond_var{kernel.System()},
    m_address_arbiter{kernel.System()},
    m_handle_table{kernel},
    m_exclusive_monitor{},
    m_memory{kernel.System()}
{
}

KProcess::~KProcess() = default;

Result KProcess::LoadFromMetadata(const IProgramMetadata & metadata, std::size_t code_size, KProcessAddress aslr_space_start, bool is_hbl)
{
    // Create a resource limit for the process.
    const auto pool = (KMemoryManager::Pool)metadata.GetPoolPartition();
    auto physical_memory_size = m_kernel.MemoryManager().GetSize(pool);
    if (pool == KMemoryManager::Pool::Application) {
        // The host page margin is not memory the process can use.
        physical_memory_size -= Board::Nintendo::Nx::KSystemControl::Init::GetHostPageMemoryMargin();
    }
    auto * res_limit = Kernel::CreateResourceLimitForProcess(m_kernel.System(), physical_memory_size);

    // Ensure we maintain a clean state on exit.
    SCOPE_EXIT
    {
        res_limit->Close();
    };

    // Declare flags and code address.
    Svc::CreateProcessFlag flag{};
    uint64_t code_address{};

    // Determine if we are an application.
    if (pool == KMemoryManager::Pool::Application)
    {
        flag |= Svc::CreateProcessFlag::IsApplication;
    }

    // If we are 64-bit, create as such.
    if (metadata.Is64BitProgram())
    {
        flag |= Svc::CreateProcessFlag::Is64Bit;
    }

    // Set the address space type and code address.
    switch (metadata.GetAddressSpaceType())
    {
    case ProgramAddressSpaceType::Is39Bit:
        flag |= Svc::CreateProcessFlag::AddressSpace64Bit;

        // For 39-bit processes, the ASLR region starts at 0x800'0000 and is ~512GiB large.
        // However, some (buggy) programs/libraries like skyline incorrectly depend on the
        // existence of ASLR pages before the entry point, so we will adjust the load address
        // to point to about 2GiB into the ASLR region.
        code_address = 0x8000'0000;
        break;
    case ProgramAddressSpaceType::Is36Bit:
        flag |= Svc::CreateProcessFlag::AddressSpace64BitDeprecated;
        code_address = 0x800'0000;
        break;
    case ProgramAddressSpaceType::Is32Bit:
        flag |= Svc::CreateProcessFlag::AddressSpace32Bit;
        code_address = 0x20'0000;
        break;
    case ProgramAddressSpaceType::Is32BitNoMap:
        flag |= Svc::CreateProcessFlag::AddressSpace32BitWithoutAlias;
        code_address = 0x20'0000;
        break;
    }

    Svc::CreateProcessParameter params{
        .name = {},
        .version = {},
        .program_id = metadata.GetTitleID(),
        .code_address = code_address + aslr_space_start.GetValue(),
        .code_num_pages = static_cast<int32_t>(code_size / PageSize),
        .flags = flag,
        .reslimit = Svc::InvalidHandle,
        .system_resource_num_pages = static_cast<int32_t>(metadata.GetSystemResourceSize() / PageSize),
    };

    // Set the process name.
    const auto & name = metadata.GetName();
    size_t name_len = strlen(name) + 1;
    std::memcpy(params.name.data(), name, std::min(name_len, sizeof(params.name)));

    // Initialize for application process.
    R_TRY(this->Initialize(params, std::span<const uint32_t>(metadata.GetKernelCapabilities(), metadata.GetKernelCapabilitiesSize()), res_limit, pool, aslr_space_start));

    // Assign remaining properties.
    m_is_hbl = is_hbl;
    m_ideal_core_id = metadata.GetMainThreadCore();

    // Set up emulation context.
    this->InitializeInterfaces();

    // We succeeded.
    R_SUCCEED();
}

void KProcess::LoadModule(const IModuleInfo & module, KProcessAddress base_addr)
{
    this->GetCoreMemory().WriteBlock(base_addr, module.Data(), module.DataSize());

    m_page_table.SetProcessMemoryPermission((KProcessAddress)(module.CodeSegmentAddr()) + base_addr, module.CodeSegmentSize(), Svc::MemoryPermission::ReadExecute);
    m_page_table.SetProcessMemoryPermission((KProcessAddress)(module.RODataSegmentAddr()) + base_addr, module.RODataSegmentSize(), Svc::MemoryPermission::Read);
    m_page_table.SetProcessMemoryPermission((KProcessAddress)(module.DataSegmentAddr()) + base_addr, module.DataSegmentSize(), Svc::MemoryPermission::ReadWrite);

    if (this->IsApplication() && this->Is64Bit() && module.CodeSegmentSize() != 0)
    {
        const uint64_t code_va = base_addr.GetValue() + module.CodeSegmentAddr();
        const uint64_t code_off = module.CodeSegmentOffset();
        const uint64_t code_sz = module.CodeSegmentSize();
        const uint8_t * code_bytes = (code_off <= module.DataSize() && code_sz <= module.DataSize() - code_off)
                                         ? (module.Data() + code_off)
                                         : nullptr;
        m_kernel.System().GetSystemModules().Cpu().RegisterCodeModule(
            code_va, code_sz, code_bytes, code_bytes ? static_cast<uint32_t>(code_sz) : 0);
        // Code written at load (HLE Zstd trampolines) lives in a cave after the data. Without its
        // own module the AOT tier cannot compile it, and every call would run in the JIT.
        const uint64_t cave_off = module.CaveSegmentAddr();
        const uint64_t cave_sz = module.CaveSegmentSize();
        if (cave_sz != 0 && cave_off <= module.DataSize() && cave_sz <= module.DataSize() - cave_off)
        {
            m_kernel.System().GetSystemModules().Cpu().RegisterCodeModule(
                base_addr.GetValue() + cave_off, cave_sz, module.Data() + cave_off, static_cast<uint32_t>(cave_sz));
        }
    }

#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    const uint64_t cave_size = module.CaveSegmentSize();
    if (this->IsApplication() && g_settings->GetBool(NXCpuSetting::NceEnabled) && cave_size != 0)
    {
        // Patch set caves: the host runs them, as it does the patch section. They are outside the module's segments,
        // so the guest keeps them unmapped, as rtld would take an executable region for a module.
        auto & buffer = m_kernel.System().DeviceMemory().buffer;
        buffer.Protect(base_addr.GetValue() + module.CaveSegmentAddr(), cave_size, Common::MemoryPermission::Read | Common::MemoryPermission::Execute);
    }
    const uint64_t patch_size = module.PatchSegmentSize();
    if (this->IsApplication() && g_settings->GetBool(NXCpuSetting::NceEnabled) && patch_size != 0)
    {
        auto & buffer = m_kernel.System().DeviceMemory().buffer;
        const uint64_t code_addr = module.CodeSegmentAddr();
        const uint64_t code_size = module.CodeSegmentSize();
        const uint64_t patch_addr = module.PatchSegmentAddr();
#if defined(__APPLE__)
        // The guest permission is the host one there, so make the patch section executable
        // for the host after hiding it from the guest.
        m_page_table.SetProcessMemoryPermission((KProcessAddress)(patch_addr) + base_addr, patch_size, Svc::MemoryPermission::None);
        buffer.Protect(base_addr.GetValue() + patch_addr, patch_size, Common::MemoryPermission::Read | Common::MemoryPermission::Execute);
        (void)code_addr;
        (void)code_size;
#else
        buffer.Protect(base_addr.GetValue() + code_addr, code_size, Common::MemoryPermission::Read | Common::MemoryPermission::Execute);
        buffer.Protect(base_addr.GetValue() + patch_addr, patch_size, Common::MemoryPermission::Read | Common::MemoryPermission::Execute);
        m_page_table.SetProcessMemoryPermission((KProcessAddress)(patch_addr) + base_addr, patch_size, Svc::MemoryPermission::None);
#endif
    }
#endif
}

void KProcess::InitializeInterfaces()
{
    ICpu & cpu = m_kernel.System().GetSystemModules().Cpu();
    m_exclusive_monitor.reset(cpu.CreateExclusiveMonitor(this->GetCoreMemory()));
    for (uint32_t i = 0; i < Hardware::NUM_CPU_CORES; i++)
    {
        m_cpucore[i].reset(cpu.CreateCpuCore(m_kernel.System(), this->Is64Bit(), m_kernel.IsMulticore(), *this, i));
    }
}

void KProcess::LogBacktrace(ICpuCore & cpuCore)
{
    CpuThreadContext ctx;
    cpuCore.GetContext(ctx);

    LOG_ERROR(Core_ARM, "Backtrace, sp={:016X}, pc={:016X}", ctx.sp, ctx.pc);
    LOG_ERROR(Core_ARM,
              "Registers: x0={:016X} x1={:016X} x2={:016X} x3={:016X} x4={:016X} x5={:016X} x6={:016X} x7={:016X}",
              ctx.r[0], ctx.r[1], ctx.r[2], ctx.r[3], ctx.r[4], ctx.r[5], ctx.r[6], ctx.r[7]);
    LOG_ERROR(Core_ARM,
              "Registers: x8={:016X} x9={:016X} x10={:016X} x11={:016X} x12={:016X} x13={:016X} x14={:016X} x15={:016X}",
              ctx.r[8], ctx.r[9], ctx.r[10], ctx.r[11], ctx.r[12], ctx.r[13], ctx.r[14], ctx.r[15]);
    LOG_ERROR(Core_ARM,
              "Registers: x16={:016X} x17={:016X} x18={:016X} x19={:016X} x20={:016X} x21={:016X} x22={:016X}",
              ctx.r[16], ctx.r[17], ctx.r[18], ctx.r[19], ctx.r[20], ctx.r[21], ctx.r[22]);
    LOG_ERROR(Core_ARM,
              "Registers: x23={:016X} x24={:016X} x25={:016X} x26={:016X} x27={:016X} x28={:016X} tpidr={:016X}",
              ctx.r[23], ctx.r[24], ctx.r[25], ctx.r[26], ctx.r[27], ctx.r[28], ctx.tpidr);
    LOG_ERROR(Core_ARM, "Registers: fp={:016X} lr={:016X} pstate={:08X}", ctx.fp, ctx.lr, ctx.pstate);
    DiagnoseCrash(ctx);
    LOG_ERROR(Core_ARM, "{:20}{:20}{:20}{:20}{}", "Module Name", "Address", "Original Address", "Offset", "Symbol");
    LOG_ERROR(Core_ARM, "");
    const auto backtrace = Core::GetBacktraceFromContext(this, ctx);
    for (const auto & entry : backtrace)
    {
        LOG_ERROR(Core_ARM, "{:20}{:016X}    {:016X}    {:016X}    {}", entry.module, entry.address, entry.original_address, entry.offset, entry.name);
    }
}

void KProcess::DiagnoseCrash(const CpuThreadContext & ctx)
{
    // Only the first crashes of a session: a crashed thread can loop on the same fault
    static std::atomic<int> crashes{0};
    if (crashes.fetch_add(1) >= 3)
    {
        return;
    }
    namespace J = Common::GuestWriteJournal;
    Core::Memory::Memory & memory = GetCoreMemory();
    std::vector<std::pair<const char *, uint64_t>> values;
    static constexpr const char * names[29] = {"x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
        "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20",
        "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28"};
    for (size_t i = 0; i < 29; ++i)
    {
        values.emplace_back(names[i], ctx.r[i]);
    }
    values.emplace_back("fp", ctx.fp);
    values.emplace_back("sp", ctx.sp);
    values.emplace_back("lr", ctx.lr);
    values.emplace_back("pc", ctx.pc);
    std::vector<J::Focus> focus;
    for (const auto & [name, value] : values)
    {
        const uint64_t va = value & 0xFFFFFFFFFFFFULL;
        uint8_t * const host = va >= 0x1000 ? memory.GetPointerSilent(va) : nullptr;
        if (host == nullptr)
        {
            // A broken pointer: watch the object its high half points into too
            if (va >= 0x100000000ULL)
            {
                focus.push_back({va, 0});
            }
            continue;
        }
        focus.push_back({va, reinterpret_cast<uint64_t>(host)});
        // Memory around the pointer, 16-byte rows from -0x40 to +0x80
        for (int64_t offset = -0x40; offset < 0x80; offset += 0x10)
        {
            const uint64_t row = (va & ~uint64_t{0xF}) + offset;
            const uint8_t * const row_ptr = memory.GetPointerSilent(row);
            if (row_ptr == nullptr)
            {
                continue;
            }
            uint64_t lo, hi;
            std::memcpy(&lo, row_ptr, 8);
            std::memcpy(&hi, row_ptr + 8, 8);
            LOG_ERROR(Core_ARM, "[diag] {:>3} {:016X}: {:016X} {:016X}", name, row, lo, hi);
        }
    }
    // The Diag menu switches in effect, so a report tells which test it comes from
    {
        std::string flags;
        // Effective values, with the defaults of the Diag menu
        const std::pair<const char *, bool> envs[] = {{"NXEMU_DIAG_JOURNAL", true}, {"NXEMU_DIAG_SKIP_STALE", false},
            {"NXEMU_FREE_RELEASE", true}, {"NXEMU_AOT_TIER", true}, {"NXEMU_AOT_RECOMP", true},
            {"NXEMU_DIAG_JIT_GLOBAL_MONITOR", false}, {"NXEMU_DIAG_JIT_FASTMEM_CHECK", false},
            {"NXEMU_DIAG_JIT_FUSED_FMA", false}, {"NXEMU_DIAG_JIT_NO_FOLD", false}, {"NXEMU_DIAG_JIT_BASELINE", false}};
        for (const auto & [env, default_value] : envs)
        {
            flags += fmt::format(" {}={}", env, J::EnvFlag(env, default_value) ? 1 : 0);
        }
        LOG_ERROR(Core_ARM, "[diag] flags:{}", flags);
    }
    // Guest code around the fault and the callers, 4 instructions a line, to translate again offline
    const auto dumpCode = [&memory](const char * what, uint64_t address, int64_t before, int64_t after) {
        const uint64_t start = (address & ~uint64_t{0xF}) - static_cast<uint64_t>(before);
        for (uint64_t row = start; row < (address & ~uint64_t{0xF}) + static_cast<uint64_t>(after); row += 0x10)
        {
            const uint8_t * const row_ptr = memory.GetPointerSilent(row);
            if (row_ptr == nullptr)
            {
                continue;
            }
            uint32_t words[4];
            std::memcpy(words, row_ptr, sizeof(words));
            LOG_ERROR(Core_ARM, "[diag] code {:>6} {:016X}: {:08X} {:08X} {:08X} {:08X}{}", what, row, words[0], words[1],
                      words[2], words[3], address >= row && address < row + 0x10 ? " <" : "");
        }
    };
    dumpCode("pc", ctx.pc, 0x100, 0x40);
    dumpCode("lr", ctx.lr, 0x80, 0x20);
    {
        const auto backtrace = Core::GetBacktraceFromContext(this, ctx);
        size_t frame = 0;
        for (const auto & entry : backtrace)
        {
            if (frame >= 8)
            {
                break;
            }
            const std::string name = fmt::format("bt{}", frame++);
            dumpCode(name.c_str(), entry.original_address, 0x60, 0x10);
        }
    }
    // JIT accesses at Automatic accuracy go through the fastmem arena, the rest through the page
    // table: a page whose two views differ is written by one side only
    {
        std::vector<uint64_t> pages;
        const auto addPage = [&pages](uint64_t va) {
            const uint64_t page = va & ~uint64_t{0xFFF};
            if (va >= 0x1000 && std::find(pages.begin(), pages.end(), page) == pages.end())
            {
                pages.push_back(page);
            }
        };
        for (const auto & [name, value] : values)
        {
            if (memory.GetPointerSilent(value & 0xFFFFFFFFFFFFULL) != nullptr)
            {
                addPage(value & 0xFFFFFFFFFFFFULL);
            }
        }
        for (uint64_t offset = 0; offset < 0x4000; offset += 0x1000)
        {
            addPage(ctx.sp + offset);
        }
        for (const uint64_t page : pages)
        {
            LOG_ERROR(Core_ARM, "[diag] fastmem {}", memory.DiagFastmemView(page));
        }
    }
    // The stack of the crashed thread: saved frame pointers and spilled pointers live there
    for (uint64_t row = (ctx.sp & ~uint64_t{0xF}) - 0x40; row < (ctx.sp & ~uint64_t{0xF}) + 0x200; row += 0x10)
    {
        const uint8_t * const row_ptr = memory.GetPointerSilent(row);
        if (row_ptr == nullptr)
        {
            continue;
        }
        uint64_t lo, hi;
        std::memcpy(&lo, row_ptr, 8);
        std::memcpy(&hi, row_ptr + 8, 8);
        LOG_ERROR(Core_ARM, "[diag] stack {:016X}: {:016X} {:016X}{}", row, lo, hi, row == (ctx.sp & ~uint64_t{0xF}) ? " <sp" : "");
    }
    Core::DumpGuestWriteJournal("guest crash", focus);
}

bool KProcess::InsertWatchpoint(KProcessAddress addr, uint64_t size, CpuDebugWatchpointType type)
{
    const auto watch{std::find_if(m_watchpoints.begin(), m_watchpoints.end(), [&](const auto & wp) {
        return wp.type == CpuDebugWatchpointType::None;
    })};

    if (watch == m_watchpoints.end())
    {
        return false;
    }

    watch->startAddress = addr.GetValue();
    watch->endAddress = addr.GetValue() + size;
    watch->type = type;

    for (KProcessAddress page = Common::AlignDown(addr.GetValue(), PageSize); page < addr + size; page += PageSize)
    {
        m_debug_page_refcounts[page]++;
        this->GetCoreMemory().MarkRegionDebug(page, PageSize, true);
    }

    return true;
}

bool KProcess::RemoveWatchpoint(KProcessAddress addr, uint64_t size, CpuDebugWatchpointType type)
{
    const auto watch{std::find_if(m_watchpoints.begin(), m_watchpoints.end(), [&](const auto & wp) {
        return wp.startAddress == addr && wp.endAddress == addr + size && wp.type == type;
    })};

    if (watch == m_watchpoints.end())
    {
        return false;
    }

    watch->startAddress = 0;
    watch->endAddress = 0;
    watch->type = CpuDebugWatchpointType::None;

    for (KProcessAddress page = Common::AlignDown(addr.GetValue(), PageSize); page < addr + size; page += PageSize)
    {
        m_debug_page_refcounts[page]--;
        if (!m_debug_page_refcounts[page])
        {
            this->GetCoreMemory().MarkRegionDebug(page, PageSize, false);
        }
    }

    return true;
}

} // namespace Kernel

#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#endif
namespace Kernel {
namespace {
#if defined(__APPLE__)
void SynchronizeNceInstruction(uint32_t* backing_word, uint64_t pc) {
    sys_dcache_flush(backing_word, sizeof(uint32_t));
    sys_icache_invalidate(reinterpret_cast<void*>(pc), sizeof(uint32_t));
}
#endif

bool InstallAtomicBranch(Core::Memory::Memory& memory, uint64_t pc, uint64_t target) {
#if defined(__APPLE__)
    const int64_t distance = static_cast<int64_t>(target) - static_cast<int64_t>(pc);
    if (distance < -(1LL << 27) || distance >= (1LL << 27) || (distance & 3) != 0) {
        return false;
    }
    uint32_t* word = reinterpret_cast<uint32_t*>(memory.GetPointerSilent(pc));
    if (word == nullptr) {
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Kernel, "InstallAtomicBranch: unmapped pc={:#x} target={:#x}", pc, target);
        }
        return false;
    }
    std::atomic_ref<uint32_t>(*word).store(0x14000000u | ((distance >> 2) & 0x03ffffffu),
                                     std::memory_order_release);
    SynchronizeNceInstruction(word, pc);
    return true;
#else
    (void)memory; (void)pc; (void)target;
    return false;
#endif
}
}
#if defined(__APPLE__) && (defined(ARCHITECTURE_arm64) || defined(__aarch64__))
bool KProcess::ExchangeNceCheatInstruction(uint64_t pc, uint32_t expected, uint32_t replacement) {
    // Fault-driven handler installation can change .text while a cheat is being evaluated.
    std::scoped_lock lock{m_nce_thunk_mutex};
    if (m_nce_read_handlers.contains(pc) || FindNceAtomicHandler(pc) != 0 ||
        m_runtime_code_metadata.FindHandler(pc) != 0 || m_runtime_code_metadata.FindRestart(pc) != 0) {
        return false;
    }
    uint32_t* word = reinterpret_cast<uint32_t*>(m_memory.TryGetPlainContiguousSpan(pc, sizeof(uint32_t)));
    if (word == nullptr ||
        !std::atomic_ref(*word).compare_exchange_strong(expected, replacement, std::memory_order_release)) {
        return false;
    }
    SynchronizeNceInstruction(word, pc);
    return true;
}
#endif

uint64_t KProcess::InstallNceReadHandler(uint64_t pc) {
    uint64_t target = 0;
    {
        std::scoped_lock lk{m_nce_thunk_mutex};
        const auto it = m_nce_read_handlers.find(pc);
        if (it == m_nce_read_handlers.end()) return 0;
        target = it->second;
    }
    if (!InstallAtomicBranch(m_memory, pc, target)) {
        return 0;
    }
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    if (profile) {
        static std::atomic<uint64_t> attempts{};
        const uint64_t n = attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0)
            std::fprintf(stderr, "[NCE-READ-THUNKS] install_attempts=%llu pc=%llx\n",
                         (unsigned long long)n, (unsigned long long)pc);
    }
    return target;
}
uint64_t KProcess::InstallNceDynamicThunk(uint64_t pc, size_t max_bytes,
                                          EmitNceThunkFn emit_fn, void* ctx) {
#if defined(__APPLE__)
    if (emit_fn == nullptr || max_bytes == 0 || (pc & 3) != 0) return 0;
    const auto branch_fits = [](uint64_t src, uint64_t dst) {
        const int64_t d = static_cast<int64_t>(dst) - static_cast<int64_t>(src);
        return d >= -(1LL << 27) && d < (1LL << 27) && (d & 3) == 0;
    };
    std::scoped_lock lk{m_nce_thunk_mutex};
    if (const auto it = m_nce_read_handlers.find(pc); it != m_nce_read_handlers.end()) {
        InstallAtomicBranch(m_memory, pc, it->second);
        return it->second;
    }
    NceThunkArena* arena = nullptr;
    for (auto& candidate : m_nce_thunk_arenas) {
        if (candidate.cursor + max_bytes <= candidate.end &&
            branch_fits(pc, candidate.cursor) &&
            branch_fits(candidate.cursor + max_bytes, pc + 4)) {
            arena = &candidate;
            break;
        }
    }
    if (arena == nullptr) return 0;
    const uint64_t thunk_va = arena->cursor;
    std::array<uint32_t, 96> words{};
    std::array<NativeCodeEntry, 64> restarts{};
    size_t word_count = 0;
    size_t restart_count = 0;
    if (!emit_fn(ctx, thunk_va, words.data(), words.size(), &word_count,
                 restarts.data(), restarts.size(), &restart_count) ||
        word_count == 0 || word_count * sizeof(uint32_t) > max_bytes) {
        return 0;
    }
    const size_t byte_len = word_count * sizeof(uint32_t);
    // Write thunk bytes into the canonical RW host backing page-by-page without triggering
    // rasterizer/watchpoint hooks, then flush dcache & icache before publishing the branch.
    const uint8_t* src_bytes = reinterpret_cast<const uint8_t*>(words.data());
    size_t written = 0;
    while (written < byte_len) {
        const uint64_t dst_va = thunk_va + written;
        const size_t page_rem = Core::Memory::YUZU_PAGESIZE - (dst_va & Core::Memory::YUZU_PAGEMASK);
        const size_t chunk = std::min(byte_len - written, page_rem);
        auto* dst_ptr = m_memory.GetPointerSilent(dst_va);
        if (dst_ptr == nullptr) return 0;
        std::memcpy(dst_ptr, src_bytes + written, chunk);
        sys_dcache_flush(dst_ptr, chunk);
        written += chunk;
    }
    sys_icache_invalidate(reinterpret_cast<void*>(thunk_va), byte_len);
    if (restart_count != 0) {
        m_runtime_code_metadata.AppendRestarts({restarts.data(), restart_count});
    }
    arena->cursor = Common::AlignUp(thunk_va + byte_len, 16ULL);
    m_nce_read_handlers.emplace(pc, thunk_va);
    if (!InstallAtomicBranch(m_memory, pc, thunk_va)) {
        return 0;
    }
    static const bool profile = std::getenv("NXEMU_NCE_READBACK_PROFILE") != nullptr;
    if (profile) {
        static std::atomic<uint64_t> dynamic_count{};
        const uint64_t n = dynamic_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0) {
            std::fprintf(stderr, "[NCE-DYNAMIC-THUNKS] installed=%llu pc=%llx arena_used_KiB=%.2f\n",
                         (unsigned long long)n, (unsigned long long)pc,
                         (arena->cursor - arena->base) / 1024.0);
        }
    }
    return thunk_va;
#else
    (void)pc; (void)max_bytes; (void)emit_fn; (void)ctx;
    return 0;
#endif
}
void KProcess::EnableNceAtomicHandlers() {
    if (m_native_atomics_enabled.exchange(true)) return;
    // Every LL/SC pair must use the same VA alias for its hardware reservation. Specialize
    // both halves together: a store to another alias may fail without ever raising a fault.
    for (const auto& [pc, target] : m_nce_atomic_handlers) InstallAtomicBranch(m_memory, pc, target);
    m_runtime_code_metadata.VisitAtomics([&](uint64_t pc, uint64_t target) { InstallAtomicBranch(m_memory, pc, target); });
}
void KProcess::PatchRuntimeAtomics() {
    if (m_native_atomics_enabled.load())
        m_runtime_code_metadata.VisitAtomics([&](uint64_t pc, uint64_t target) { InstallAtomicBranch(m_memory, pc, target); });
}
} // namespace Kernel
