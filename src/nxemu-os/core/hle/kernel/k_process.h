// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "core/hle/kernel/native_code_metadata.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <unordered_map>
#include <vector>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/cpu.h>
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_address_arbiter.h"
#include "core/hle/kernel/k_capabilities.h"
#include "core/hle/kernel/k_condition_variable.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_page_table_manager.h"
#include "core/hle/kernel/k_process_page_table.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_thread_local_page.h"
#include "core/memory.h"
#include "core/save_state/stop_point.h"

namespace SaveState
{
class Archive;
}

namespace Kernel {

struct ExclusiveMonitorDeleter
{
    void operator()(IExclusiveMonitor * monitor) const
    {
        if (monitor)
        {
            monitor->Release();
        }
    }
};

using ExclusiveMonitorPtr = std::unique_ptr<IExclusiveMonitor, ExclusiveMonitorDeleter>;

class KProcess final :
    public KAutoObjectWithSlabHeapAndContainer<KProcess, KWorkerTask>,
    public IKernelProcess
{
    KERNEL_AUTOOBJECT_TRAITS(KProcess, KSynchronizationObject);

    struct CpuCoreReleaser
    {
        void operator()(ICpuCore * p) const
        {
            if (p)
            {
                p->Release();
            }
        }
    };

public:
    enum class State
    {
        Created = static_cast<uint32_t>(Svc::ProcessState::Created),
        CreatedAttached = static_cast<uint32_t>(Svc::ProcessState::CreatedAttached),
        Running = static_cast<uint32_t>(Svc::ProcessState::Running),
        Crashed = static_cast<uint32_t>(Svc::ProcessState::Crashed),
        RunningAttached = static_cast<uint32_t>(Svc::ProcessState::RunningAttached),
        Terminating = static_cast<uint32_t>(Svc::ProcessState::Terminating),
        Terminated = static_cast<uint32_t>(Svc::ProcessState::Terminated),
        DebugBreak = static_cast<uint32_t>(Svc::ProcessState::DebugBreak),
    };

    using ThreadList = Common::IntrusiveListMemberTraits<&KThread::m_process_list_node>::ListType;

    static constexpr size_t AslrAlignment = 2_MiB;

public:
    static constexpr uint64_t InitialProcessIdMin = 1;
    static constexpr uint64_t InitialProcessIdMax = 0x50;

    static constexpr uint64_t ProcessIdMin = InitialProcessIdMax + 1;
    static constexpr uint64_t ProcessIdMax = std::numeric_limits<uint64_t>::max();

private:
    using SharedMemoryInfoList = Common::IntrusiveListBaseTraits<KSharedMemoryInfo>::ListType;
    using TLPTree =
        Common::IntrusiveRedBlackTreeBaseTraits<KThreadLocalPage>::TreeType<KThreadLocalPage>;
    using TLPIterator = TLPTree::iterator;

private:
    KProcessPageTable m_page_table;
    std::atomic<size_t> m_used_kernel_memory_size{};
    TLPTree m_fully_used_tlp_tree{};
    TLPTree m_partially_used_tlp_tree{};
    int32_t m_ideal_core_id{};
    KResourceLimit * m_resource_limit{};
    KSystemResource * m_system_resource{};
    size_t m_memory_release_hint{};
    State m_state{};
    KLightLock m_state_lock;
    KLightLock m_list_lock;
    // Guarded by m_list_lock: threads registered while it is set start suspended
    bool m_cheat_code_stopped{};
    KConditionVariable m_cond_var;
    KAddressArbiter m_address_arbiter;
    std::array<uint64_t, 4> m_entropy{};
    bool m_is_signaled{};
    bool m_is_initialized{};
    bool m_is_application{};
    bool m_is_default_application_system_resource{};
    bool m_is_hbl{};
    int64_t m_remote_memory_size{-1};
    std::array<char, 13> m_name{};
    std::atomic<uint16_t> m_num_running_threads{};
    bool m_is_waiting_for_state{};
    Svc::CreateProcessFlag m_flags{};
    KMemoryManager::Pool m_memory_pool{};
    std::atomic<int64_t> m_schedule_count{};
    KCapabilities m_capabilities{};
    uint64_t m_program_id{};
    uint64_t m_process_id{};
    KProcessAddress m_code_address{};
    size_t m_code_size{};
    size_t m_main_thread_stack_size{};
    size_t m_max_process_memory{};
    uint32_t m_version{};
    KHandleTable m_handle_table;
    KProcessAddress m_plr_address{};
    KThread * m_exception_thread{};
    ThreadList m_thread_list{};
    SharedMemoryInfoList m_shared_memory_list{};
    bool m_is_suspended{};
    bool m_is_immortal{};
    bool m_is_handle_table_initialized{};
    std::array<std::unique_ptr<ICpuCore, CpuCoreReleaser>, Hardware::MaxCoreCount> m_cpucore{};
    std::array<KThread *, Hardware::MaxCoreCount> m_running_threads{};
    std::array<uint64_t, Hardware::MaxCoreCount> m_running_thread_idle_counts{};
    std::array<uint64_t, Hardware::MaxCoreCount> m_running_thread_switch_counts{};
    std::array<KThread *, Hardware::MaxCoreCount> m_pinned_threads{};
    std::array<CpuDebugWatchpoint, Hardware::NumWatchpoints> m_watchpoints{};
    std::map<KProcessAddress, uint64_t> m_debug_page_refcounts{};
    std::atomic<int64_t> m_cpu_time{};
    std::atomic<int64_t> m_num_process_switches{};
    std::atomic<int64_t> m_num_thread_switches{};
    std::atomic<int64_t> m_num_fpu_switches{};
    std::atomic<int64_t> m_num_supervisor_calls{};
    std::atomic<int64_t> m_num_ipc_messages{};
    std::atomic<int64_t> m_num_ipc_replies{};
    std::atomic<int64_t> m_num_ipc_receives{};
    struct NceRestartRange
    {
        uint64_t begin;
        uint32_t span;
        int32_t target_delta;
    };
    struct NceRestartChunk
    {
        uint64_t min_pc;
        uint64_t max_pc;
        std::vector<NceRestartRange> ranges;
    };
    std::unordered_map<uint64_t, uint64_t> m_post_handlers{};
    std::vector<NceRestartChunk> m_nce_restart_chunks{};
    std::unordered_map<uint64_t, uint64_t> m_nce_restart_overflow{};
    Common::NativeCodeMetadata m_runtime_code_metadata;
    struct NceThunkArena
    {
        uint64_t base{};
        uint64_t end{};
        uint64_t cursor{};
    };
    std::unordered_map<uint64_t, uint64_t> m_nce_atomic_handlers;
    struct NceReadHandler
    {
        uint64_t target;
        // The instruction that it replaces, or 0 for a handler that the patcher made
        uint32_t original;
    };
    std::unordered_map<uint64_t, NceReadHandler> m_nce_read_handlers;
    std::vector<std::pair<uint64_t, uint64_t>> m_native_patches; // base, size
    std::vector<NceThunkArena> m_nce_thunk_arenas;
    std::mutex m_nce_thunk_mutex;
    std::atomic<bool> m_native_atomics_enabled{};
    ExclusiveMonitorPtr m_exclusive_monitor;
    Core::Memory::Memory m_memory;
    SaveState::StopPoint m_stop_point;

private:
    void TerminateThreads();
    void SerializeSharedMemory(SaveState::Archive & ar);
    void SerializeRunningThreads(SaveState::Archive & ar);
    Result StartTermination();
    void FinishTermination();

    void PinThread(int32_t core_id, KThread * thread)
    {
        ASSERT(0 <= core_id && core_id < static_cast<int32_t>(Hardware::EmulatedCoreCount()));
        ASSERT(thread != nullptr);
        ASSERT(m_pinned_threads[core_id] == nullptr);
        m_pinned_threads[core_id] = thread;
    }

    void UnpinThread(int32_t core_id, KThread * thread)
    {
        ASSERT(0 <= core_id && core_id < static_cast<int32_t>(Hardware::EmulatedCoreCount()));
        ASSERT(thread != nullptr);
        ASSERT(m_pinned_threads[core_id] == thread);
        m_pinned_threads[core_id] = nullptr;
    }

public:
    explicit KProcess(KernelCore & kernel);
    ~KProcess() override;

    Result Initialize(const Svc::CreateProcessParameter & params, KResourceLimit * res_limit, bool is_real);
    Result Initialize(const Svc::CreateProcessParameter & params, const KPageGroup & pg, std::span<const uint32_t> caps, KResourceLimit * res_limit, KMemoryManager::Pool pool, bool immortal);
    Result Initialize(const Svc::CreateProcessParameter & params, std::span<const uint32_t> user_caps, KResourceLimit * res_limit, KMemoryManager::Pool pool, KProcessAddress aslr_space_start);
    void Exit();

    const char * GetName() const
    {
        return m_name.data();
    }

    uint64_t GetProgramId() const
    {
        return m_program_id;
    }

    uint64_t GetProcessId() const
    {
        return m_process_id;
    }

    State GetState() const
    {
        return m_state;
    }

    uint64_t GetCoreMask() const
    {
        return m_capabilities.GetCoreMask();
    }
    uint64_t GetPhysicalCoreMask() const
    {
        return m_capabilities.GetPhysicalCoreMask();
    }
    uint64_t GetPriorityMask() const
    {
        return m_capabilities.GetPriorityMask();
    }

    int32_t GetIdealCoreId() const
    {
        return m_ideal_core_id;
    }
    void SetIdealCoreId(int32_t core_id)
    {
        m_ideal_core_id = core_id;
    }

    bool CheckThreadPriority(int32_t prio) const
    {
        return ((1ULL << prio) & this->GetPriorityMask()) != 0;
    }

    uint32_t GetCreateProcessFlags() const
    {
        return static_cast<uint32_t>(m_flags);
    }

    bool Is64Bit() const override
    {
        return True(m_flags & Svc::CreateProcessFlag::Is64Bit);
    }

    KProcessAddress GetEntryPoint() const
    {
        return m_code_address;
    }

    size_t GetMainStackSize() const
    {
        return m_main_thread_stack_size;
    }

    KMemoryManager::Pool GetMemoryPool() const
    {
        return m_memory_pool;
    }

    uint64_t GetRandomEntropy(size_t i) const
    {
        return m_entropy[i];
    }

    bool IsApplication() const override
    {
        return m_is_application;
    }

    bool IsDefaultApplicationSystemResource() const
    {
        return m_is_default_application_system_resource;
    }

    bool IsSuspended() const
    {
        return m_is_suspended;
    }
    void SetSuspended(bool suspended)
    {
        m_is_suspended = suspended;
    }

    Result Terminate();

    bool IsTerminatingOrTerminated();

    bool IsTerminated() const
    {
        return m_state == State::Terminated;
    }

    bool IsPermittedSvc(uint32_t svc_id) const
    {
        return m_capabilities.IsPermittedSvc(svc_id);
    }

    bool IsPermittedInterrupt(int32_t interrupt_id) const
    {
        return m_capabilities.IsPermittedInterrupt(interrupt_id);
    }

    bool IsPermittedDebug() const
    {
        return m_capabilities.IsPermittedDebug();
    }

    bool CanForceDebug() const
    {
        return m_capabilities.CanForceDebug();
    }

    bool IsHbl() const
    {
        return m_is_hbl;
    }

    uint32_t GetAllocateOption() const
    {
        return m_page_table.GetAllocateOption();
    }

    ThreadList & GetThreadList()
    {
        return m_thread_list;
    }
    const ThreadList & GetThreadList() const
    {
        return m_thread_list;
    }

    /// Loading a save state: ends the threads and closes the handles of the game, but keeps the
    /// process running. Then the memory is loaded, then the rest, in that order.
    void ResetToLoad();
    /// Whether the game is gone since ResetToLoad, because no state was loaded to the end after it.
    bool IsWaitingForState() const
    {
        return m_is_waiting_for_state;
    }
    /// The addresses that the game keeps in its memory. They have to be the ones of the state.
    void ExpectLayout(Common::StateArchive & ar) const;
    /// Physical pages whose content a state does not hold, because it belongs to this run of the
    /// emulator: the code of the modules, and the objects of the kernel.
    std::vector<std::pair<KPhysicalAddress, size_t>> MemoryOutsideStates();
    /// The pages of thread local regions that a failed load left, whose threads were not made
    void FreeLeftThreadLocalPages();
    void SerializeMemory(SaveState::Archive & ar);
    void Serialize(SaveState::Archive & ar);
    void StartLoadedThreads();
    void FinishLoadingThreads();

    SaveState::StopPoint & SaveStateStopPoint()
    {
        return m_stop_point;
    }

    bool EnterUserException();
    bool LeaveUserException();
    bool ReleaseUserException(KThread * thread);

    KThread * GetPinnedThread(int32_t core_id) const
    {
        ASSERT(0 <= core_id && core_id < static_cast<int32_t>(Hardware::EmulatedCoreCount()));
        return m_pinned_threads[core_id];
    }

    const Svc::SvcAccessFlagSet & GetSvcPermissions() const
    {
        return m_capabilities.GetSvcPermissions();
    }

    KResourceLimit * GetResourceLimit() const
    {
        return m_resource_limit;
    }

    bool ReserveResource(Svc::LimitableResource which, int64_t value);
    bool ReserveResource(Svc::LimitableResource which, int64_t value, int64_t timeout);
    void ReleaseResource(Svc::LimitableResource which, int64_t value);
    void ReleaseResource(Svc::LimitableResource which, int64_t value, int64_t hint);

    KLightLock & GetStateLock()
    {
        return m_state_lock;
    }
    KLightLock & GetListLock()
    {
        return m_list_lock;
    }

    IKProcessPageTable & GetPageTable() override
    {
        return m_page_table;
    }

    KProcessPageTable & GetKPageTable()
    {
        return m_page_table;
    }
    const KProcessPageTable & GetKPageTable() const
    {
        return m_page_table;
    }

    KHandleTable & GetHandleTable()
    {
        return m_handle_table;
    }
    const KHandleTable & GetHandleTable() const
    {
        return m_handle_table;
    }

    size_t GetUsedUserPhysicalMemorySize() const;
    size_t GetTotalUserPhysicalMemorySize() const;
    size_t GetUsedNonSystemUserPhysicalMemorySize() const;
    size_t GetTotalNonSystemUserPhysicalMemorySize() const;

    Result AddSharedMemory(KSharedMemory* shmem, KProcessAddress address, size_t size);
    void RemoveSharedMemory(KSharedMemory* shmem, KProcessAddress address, size_t size);

    Result CreateThreadLocalRegion(KProcessAddress* out);
    Result DeleteThreadLocalRegion(KProcessAddress addr);

    KProcessAddress GetProcessLocalRegionAddress() const
    {
        return m_plr_address;
    }

    KThread * GetExceptionThread() const
    {
        return m_exception_thread;
    }

    void AddCpuTime(int64_t diff)
    {
        m_cpu_time += diff;
    }
    int64_t GetCpuTime()
    {
        return m_cpu_time.load();
    }

    int64_t GetScheduledCount() const
    {
        return m_schedule_count.load(std::memory_order_acquire);
    }
    void IncrementScheduledCount()
    {
        // Mutated only under the global scheduler lock; release-store publishes
        // updates to lock-free yield fast-path checks on other cores.
        m_schedule_count.store(m_schedule_count.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    void IncrementRunningThreadCount();
    void DecrementRunningThreadCount();

    size_t GetRequiredSecureMemorySizeNonDefault() const
    {
        if (!this->IsDefaultApplicationSystemResource() && m_system_resource->IsSecureResource())
        {
            auto * secure_system_resource = static_cast<KSecureSystemResource *>(m_system_resource);
            return secure_system_resource->CalculateRequiredSecureMemorySize();
        }

        return 0;
    }

    size_t GetRequiredSecureMemorySize() const
    {
        if (m_system_resource->IsSecureResource())
        {
            auto * secure_system_resource = static_cast<KSecureSystemResource *>(m_system_resource);
            return secure_system_resource->CalculateRequiredSecureMemorySize();
        }

        return 0;
    }

    size_t GetTotalSystemResourceSize() const
    {
        if (!this->IsDefaultApplicationSystemResource() && m_system_resource->IsSecureResource())
        {
            auto * secure_system_resource = static_cast<KSecureSystemResource *>(m_system_resource);
            return secure_system_resource->GetSize();
        }

        return 0;
    }

    bool SupportsRemoteMemory() const
    {
        return m_remote_memory_size >= 0;
    }
    int64_t GetRemoteMemorySize() const
    {
        return m_remote_memory_size;
    }

    size_t GetUsedSystemResourceSize() const
    {
        if (!this->IsDefaultApplicationSystemResource() && m_system_resource->IsSecureResource())
        {
            auto * secure_system_resource = static_cast<KSecureSystemResource *>(m_system_resource);
            return secure_system_resource->GetUsedSize();
        }

        return 0;
    }

    void SetRunningThread(int32_t core, KThread * thread, uint64_t idle_count, uint64_t switch_count)
    {
        m_running_threads[core] = thread;
        m_running_thread_idle_counts[core] = idle_count;
        m_running_thread_switch_counts[core] = switch_count;
    }

    void ClearRunningThread(KThread * thread)
    {
        for (size_t i = 0; i < m_running_threads.size(); ++i)
        {
            if (m_running_threads[i] == thread)
            {
                m_running_threads[i] = nullptr;
            }
        }
    }

    const KSystemResource & GetSystemResource() const
    {
        return *m_system_resource;
    }

    const KMemoryBlockSlabManager & GetMemoryBlockSlabManager() const
    {
        return m_system_resource->GetMemoryBlockSlabManager();
    }
    const KBlockInfoManager & GetBlockInfoManager() const
    {
        return m_system_resource->GetBlockInfoManager();
    }
    const KPageTableManager & GetPageTableManager() const
    {
        return m_system_resource->GetPageTableManager();
    }

    KThread * GetRunningThread(int32_t core) const
    {
        return m_running_threads[core];
    }
    uint64_t GetRunningThreadIdleCount(int32_t core) const
    {
        return m_running_thread_idle_counts[core];
    }
    uint64_t GetRunningThreadSwitchCount(int32_t core) const
    {
        return m_running_thread_switch_counts[core];
    }

    void RegisterThread(KThread* thread);
    // Suspends (or resumes) every thread for a cheat code write, threads created meanwhile included
    void SetCheatCodeStopped(bool stopped);
    void UnregisterThread(KThread* thread);

    Result Run(int32_t priority, size_t stack_size);

    Result Reset();

    void SetDebugBreak()
    {
        if (m_state == State::RunningAttached)
        {
            this->ChangeState(State::DebugBreak);
        }
    }

    /// Marks a running process as crashed, which signals it so its owner can end it.
    void SetCrashed()
    {
        if (m_state == State::Running || m_state == State::RunningAttached)
        {
            this->ChangeState(State::Crashed);
        }
    }

    void SetAttached()
    {
        if (m_state == State::DebugBreak)
        {
            this->ChangeState(State::RunningAttached);
        }
    }

    Result SetActivity(Svc::ProcessActivity activity);

    void PinCurrentThread();
    void UnpinCurrentThread();
    void UnpinThread(KThread * thread);

    void SignalConditionVariable(uintptr_t cv_key, int32_t count)
    {
        return m_cond_var.Signal(cv_key, count);
    }

    Result WaitConditionVariable(KProcessAddress address, uintptr_t cv_key, uint32_t tag, int64_t ns)
    {
        R_RETURN(m_cond_var.Wait(address, cv_key, tag, ns));
    }

    Result SignalAddressArbiter(uintptr_t address, Svc::SignalType signal_type, int32_t value, int32_t count)
    {
        R_RETURN(m_address_arbiter.SignalToAddress(address, signal_type, value, count));
    }

    Result WaitAddressArbiter(uintptr_t address, Svc::ArbitrationType arb_type, int32_t value, int64_t timeout)
    {
        R_RETURN(m_address_arbiter.WaitForAddress(address, arb_type, value, timeout));
    }

    Result GetThreadList(int32_t* out_num_threads, KProcessAddress out_thread_ids, int32_t max_out_count);

    static void Switch(KProcess* cur_process, KProcess* next_process);

    uint64_t FindPostHandler(uint64_t pc) const override
    {
        const auto it = m_post_handlers.find(pc);
        if (it == m_post_handlers.end())
        {
            return m_runtime_code_metadata.FindHandler(pc);
        }
        return it->second;
    }

    void RegisterPostHandler(uint64_t module_text, uint64_t patch_text) override
    {
        m_post_handlers.insert_or_assign(module_text, patch_text);
    }

    void RegisterNativePatch(uint64_t base, uint64_t size) override
    {
        m_native_patches.emplace_back(base, size);
    }

    size_t GetCodeSize() const
    {
        return m_code_size;
    }

    // Whether the address is in code that replaces instructions of the game
    bool IsInNativePatch(uint64_t pc);

    uint64_t GetNceRestartPc(uint64_t pc) const override
    {
        for (auto chunk_it = m_nce_restart_chunks.rbegin(); chunk_it != m_nce_restart_chunks.rend(); ++chunk_it)
        {
            if (pc < chunk_it->min_pc || pc >= chunk_it->max_pc)
            {
                continue;
            }
            const auto & ranges = chunk_it->ranges;
            const auto it = std::upper_bound(
                ranges.begin(), ranges.end(), pc,
                [](uint64_t addr, const NceRestartRange & r) { return addr < r.begin; });
            if (it != ranges.begin())
            {
                const auto & r = *std::prev(it);
                if (pc < r.begin + r.span && ((pc - r.begin) & 3ULL) == 0)
                {
                    return static_cast<uint64_t>(static_cast<int64_t>(r.begin) + r.target_delta);
                }
            }
        }
        if (!m_nce_restart_overflow.empty())
        {
            const auto it = m_nce_restart_overflow.find(pc);
            if (it != m_nce_restart_overflow.end()) return it->second;
        }
        const auto restart = m_runtime_code_metadata.FindRestart(pc);
        return restart ? restart : pc;
    }

    void RegisterNceRestartPc(uint64_t interrupted_pc, uint64_t restart_pc) override
    {
        const int64_t delta = static_cast<int64_t>(restart_pc) - static_cast<int64_t>(interrupted_pc);
        if (delta < std::numeric_limits<int32_t>::min() || delta > std::numeric_limits<int32_t>::max())
        {
            m_nce_restart_overflow.insert_or_assign(interrupted_pc, restart_pc);
            return;
        }
        if (!m_nce_restart_chunks.empty())
        {
            auto & chunk = m_nce_restart_chunks.back();
            if (interrupted_pc >= chunk.max_pc)
            {
                if (!chunk.ranges.empty())
                {
                    auto & last = chunk.ranges.back();
                    if (last.begin + last.span == interrupted_pc &&
                        static_cast<uint64_t>(static_cast<int64_t>(last.begin) + last.target_delta) == restart_pc &&
                        last.span <= std::numeric_limits<uint32_t>::max() - 4U)
                    {
                        last.span += 4U;
                        chunk.max_pc = interrupted_pc + 4U;
                        return;
                    }
                }
                chunk.ranges.push_back({interrupted_pc, 4U, static_cast<int32_t>(delta)});
                chunk.max_pc = interrupted_pc + 4U;
                return;
            }
        }
        NceRestartChunk chunk{};
        chunk.min_pc = interrupted_pc;
        chunk.max_pc = interrupted_pc + 4U;
        chunk.ranges.push_back({interrupted_pc, 4U, static_cast<int32_t>(delta)});
        m_nce_restart_chunks.push_back(std::move(chunk));
    }

    uint64_t FindNceAtomicHandler(uint64_t pc) const override {
        const auto it = m_nce_atomic_handlers.find(pc);
        return it != m_nce_atomic_handlers.end() ? it->second : m_runtime_code_metadata.FindAtomic(pc);
    }
    void RegisterNceAtomicHandler(uint64_t pc, uint64_t handler) override {
        m_nce_atomic_handlers.insert_or_assign(pc, handler);
    }

    void RegisterNceReadHandler(uint64_t pc, uint64_t handler) override {
        m_nce_read_handlers.insert_or_assign(pc, NceReadHandler{handler, 0});
    }
    uint64_t InstallNceReadHandler(uint64_t pc) override;
    // Puts back the instructions of a module that dynamic thunks replaced.
    void RestoreNceInstructions(uint64_t base, uint64_t size);
#if defined(__APPLE__) && (defined(ARCHITECTURE_arm64) || defined(__aarch64__))
    // The caller holds the page-table lock and has validated the source and both instructions.
    bool ExchangeNceCheatInstruction(uint64_t pc, uint32_t expected, uint32_t replacement);
#endif
    void RegisterNceThunkArena(uint64_t base, uint64_t size) override {
        if (size == 0) return;
        std::scoped_lock lk{m_nce_thunk_mutex};
        m_nce_thunk_arenas.push_back({base, base + size, base});
    }
    uint64_t InstallNceDynamicThunk(uint64_t pc, size_t max_bytes,
                                    EmitNceThunkFn emit_fn, void * ctx) override;
    void EnableNceAtomicHandlers() override;
    void PatchRuntimeAtomics();

    Common::NativeCodeMetadata& RuntimeCodeMetadata() { return m_runtime_code_metadata; }

    ICpuCore * GetCpuCore(int32_t coreIndex) const
    {
        return m_cpucore[coreIndex].get();
    }

public:
    // Attempts to insert a watchpoint into a free slot. Returns false if none are available.
    bool InsertWatchpoint(KProcessAddress addr, uint64_t size, CpuDebugWatchpointType type);

    // Attempts to remove the watchpoint specified by the given parameters.
    bool RemoveWatchpoint(KProcessAddress addr, uint64_t size, CpuDebugWatchpointType type);

    const std::array<CpuDebugWatchpoint, Hardware::NumWatchpoints> & GetWatchpoints() const
    {
        return m_watchpoints;
    }

public:
    Result LoadFromMetadata(const IProgramMetadata & metadata, std::size_t code_size, KProcessAddress aslr_space_start, bool is_hbl);

    void LoadModule(const IModuleInfo & module, KProcessAddress base_addr);

    void InitializeInterfaces();

    IMemory & GetMemory() override
    {
        return m_memory;
    }

    Core::Memory::Memory & GetCoreMemory()
    {
        return m_memory;
    }

    IExclusiveMonitor & GetExclusiveMonitor() const
    {
        return *m_exclusive_monitor;
    }

    void LogBacktrace(ICpuCore & cpuCore) override;

public:
    // Overridden parent functions.
    bool IsInitialized() const override
    {
        return m_is_initialized;
    }

    static void PostDestroy(uintptr_t arg)
    {
    }

    void Finalize() override;

    uint64_t GetIdImpl() const
    {
        return this->GetProcessId();
    }
    uint64_t GetId() const override
    {
        return this->GetIdImpl();
    }

    virtual bool IsSignaled() const override
    {
        ASSERT(KScheduler::IsSchedulerLockedByCurrentThread(m_kernel));
        return m_is_signaled;
    }

    void DoWorkerTaskImpl();

private:
    void ChangeState(State new_state)
    {
        if (m_state != new_state)
        {
            m_state = new_state;
            m_is_signaled = true;
            this->NotifyAvailable();
        }
    }

    Result InitializeHandleTable(int32_t size)
    {
        // Try to initialize the handle table.
        R_TRY(m_handle_table.Initialize(size));

        // We succeeded, so note that we did.
        m_is_handle_table_initialized = true;
        R_SUCCEED();
    }

    void FinalizeHandleTable()
    {
        // Finalize the table.
        m_handle_table.Finalize();

        // Note that the table is finalized.
        m_is_handle_table_initialized = false;
    }
};

} // namespace Kernel
