// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <nxemu-module-spec/cpu.h>
#include "common/intrusive_list.h"
#include <cstdint>
#include "yuzu_common/common_funcs.h"

#include "common/intrusive_red_black_tree.h"
#include "common/scratch_buffer.h"
#include "common/spin_lock.h"
#include "core/hle/kernel/k_affinity_mask.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_spin_lock.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_timer_task.h"
#include "core/hle/kernel/k_typed_address.h"
#include "core/hle/kernel/k_worker_task.h"
#include "core/hle/kernel/slab_helpers.h"
#include "core/hle/kernel/svc_common.h"
#include "core/hle/kernel/svc_types.h"
#include "core/hle/result.h"
#include "core/hle_execution_time.h"

namespace Common
{
class Fiber;
class StateArchive;
}

namespace SaveState
{
class Archive;
}

namespace Core
{
namespace Memory
{
class Memory;
}
class System;
} // namespace Core

namespace Kernel
{

class GlobalSchedulerContext;
class KernelCore;
class KProcess;
class KScheduler;
class KThreadQueue;

using KThreadFunction = KProcessAddress;

enum class ThreadType : uint32_t
{
    Main = 0,
    Kernel = 1,
    HighPriority = 2,
    User = 3,
    Dummy = 100, // Special thread type for emulation purposes only
};
DECLARE_ENUM_FLAG_OPERATORS(ThreadType);

enum class SuspendType : uint32_t
{
    Process = 0,
    Thread = 1,
    Debug = 2,
    Backtrace = 3,
    Init = 4,
    System = 5,
    // The cheat engine stops the application while it rewrites code that native code execution runs
    CheatCode = 6,
    // The thread waits before its next instruction while a state is saved or loaded
    SaveState = 7,

    Count,
};

enum class ThreadState : uint16_t
{
    Initialized = 0,
    Waiting = 1,
    Runnable = 2,
    Terminated = 3,

    SuspendShift = 4,
    Mask = (1 << SuspendShift) - 1,

    ProcessSuspended = (1 << (0 + SuspendShift)),
    ThreadSuspended = (1 << (1 + SuspendShift)),
    DebugSuspended = (1 << (2 + SuspendShift)),
    BacktraceSuspended = (1 << (3 + SuspendShift)),
    InitSuspended = (1 << (4 + SuspendShift)),
    SystemSuspended = (1 << (5 + SuspendShift)),
    CheatCodeSuspended = (1 << (6 + SuspendShift)),
    SaveStateSuspended = (1 << (7 + SuspendShift)),

    SuspendFlagMask = ((1 << 8) - 1) << SuspendShift,
};
DECLARE_ENUM_FLAG_OPERATORS(ThreadState);

enum class DpcFlag : uint32_t
{
    Terminating = (1 << 0),
    Terminated = (1 << 1),
};

enum class ThreadWaitReasonForDebugging : uint32_t
{
    None,            ///< Thread is not waiting
    Sleep,           ///< Thread is waiting due to a SleepThread SVC
    IPC,             ///< Thread is waiting for the reply from an IPC request
    Synchronization, ///< Thread is waiting due to a WaitSynchronization SVC
    ConditionVar,    ///< Thread is waiting due to a WaitProcessWideKey SVC
    Arbitration,     ///< Thread is waiting due to a SignalToAddress/WaitForAddress SVC
    Suspended,       ///< Thread is waiting due to process suspension
};

enum class StepState : uint32_t
{
    NotStepping,   ///< Thread is not currently stepping
    StepPending,   ///< Thread will step when next scheduled
    StepPerformed, ///< Thread has stepped, waiting to be scheduled again
};

void SetCurrentThread(KernelCore & kernel, KThread * thread);
KThread * GetCurrentThreadPointer(KernelCore & kernel);
KThread & GetCurrentThread(KernelCore & kernel);
KProcess * GetCurrentProcessPointer(KernelCore & kernel);
KProcess & GetCurrentProcess(KernelCore & kernel);
int32_t GetCurrentCoreId(KernelCore & kernel);
Core::Memory::Memory & GetCurrentMemory(KernelCore & kernel);

class KThread final :
    public KAutoObjectWithSlabHeapAndContainer<KThread, KWorkerTask>,
    public Common::IntrusiveListBaseNode<KThread>,
    public KTimerTask,
    public IKernelThread
{
    KERNEL_AUTOOBJECT_TRAITS(KThread, KSynchronizationObject);

private:
    friend class KScheduler;
    friend class KProcess;

public:
    static constexpr int32_t DefaultThreadPriority = 44;
    // Owned by this fiber, including suspension and migration between host threads.
    Core::Timing::HleExecutionTime hle_execution;
    // Serialized by the scheduler lock; dies with the actor instead of leaving
    // an entry indexed by a monotonically increasing thread id.
    uint64_t hle_available_time{};
    void SuspendHleExecution() {
        if (hle_execution.IsCollecting())
            hle_execution.Suspend(Core::Timing::ReadNativeThreadTimeNs());
    }
    void ResumeHleExecution() {
        if (hle_execution.IsCollecting())
            hle_execution.Resume(Core::Timing::ReadNativeThreadTimeNs());
    }

    static constexpr int32_t IdleThreadPriority = Svc::LowestThreadPriority + 1;
    static constexpr int32_t DummyThreadPriority = Svc::LowestThreadPriority + 2;

    explicit KThread(KernelCore & kernel);
    ~KThread() override;

public:
    using WaiterList = Common::IntrusiveListBaseTraits<KThread>::ListType;

    /**
     * Gets the thread's current priority
     * @return The current thread's priority
     */
    int32_t GetPriority() const
    {
        return m_priority;
    }

    /**
     * Sets the thread's current priority.
     * @param priority The new priority.
     */
    void SetPriority(int32_t value)
    {
        m_priority = value;
    }

    /**
     * Gets the thread's nominal priority.
     * @return The current thread's nominal priority.
     */
    int32_t GetBasePriority() const
    {
        return m_base_priority;
    }

    /**
     * Gets the thread's thread ID
     * @return The thread's ID
     */
    uint64_t GetThreadId() const
    {
        return m_thread_id;
    }

    void ContinueIfHasKernelWaiters()
    {
        if (GetNumKernelWaiters() > 0)
        {
            Continue();
        }
    }

    void SetBasePriority(int32_t value);

    Result Run();

    void Exit();

    Result Terminate();

    ThreadState RequestTerminate();

    uint32_t GetSuspendFlags() const
    {
        return m_suspend_allowed_flags & m_suspend_request_flags;
    }

    bool IsSuspended() const
    {
        return GetSuspendFlags() != 0;
    }

    bool IsSuspendRequested(SuspendType type) const
    {
        return (m_suspend_request_flags &
                (1U << (static_cast<uint32_t>(ThreadState::SuspendShift) + static_cast<uint32_t>(type)))) !=
               0;
    }

    bool IsSuspendRequested() const
    {
        return m_suspend_request_flags != 0;
    }

    void RequestSuspend(SuspendType type);

    void Resume(SuspendType type);

    void TrySuspend();

    void UpdateState();

    void Continue();

    constexpr void SetSyncedIndex(int32_t index)
    {
        m_synced_index = index;
    }

    constexpr int32_t GetSyncedIndex() const
    {
        return m_synced_index;
    }

    constexpr void SetWaitResult(Result wait_res)
    {
        m_wait_result = wait_res;
    }

    constexpr Result GetWaitResult() const
    {
        return m_wait_result;
    }

    /*
     * Returns the Thread Local Storage address of the current thread
     * @returns Address of the thread's TLS
     */
    KProcessAddress GetTlsAddress() const
    {
        return m_tls_address;
    }

    /*
     * Returns the value of the TPIDR_EL0 Read/Write system register for this thread.
     * @returns The value of the TPIDR_EL0 register.
     */
    uint64_t GetTpidrEl0() const
    {
        return m_thread_context.tpidr;
    }

    /// Sets the value of the TPIDR_EL0 Read/Write system register for this thread.
    void SetTpidrEl0(uint32_t value) 
    {
        m_thread_context.tpidr = value;
    }

    void CloneFpuStatus();

    CpuThreadContext & GetContext()
    {
        return m_thread_context;
    }

    const CpuThreadContext GetContext() const
    {
        return m_thread_context;
    }

    std::shared_ptr<Common::Fiber>& GetHostContext();

    ThreadState GetState() const
    {
        return m_thread_state.load(std::memory_order_relaxed) & ThreadState::Mask;
    }

    ThreadState GetRawState() const
    {
        return m_thread_state.load(std::memory_order_relaxed);
    }

    void SetState(ThreadState state);

    StepState GetStepState() const
    {
        return m_step_state;
    }

    void SetStepState(StepState state)
    {
        m_step_state = state;
    }

    int64_t GetLastScheduledTick() const
    {
        return m_last_scheduled_tick;
    }

    void SetLastScheduledTick(int64_t tick)
    {
        m_last_scheduled_tick = tick;
    }

    void AddCpuTime(int32_t core_id, int64_t amount)
    {
        m_cpu_time += amount;
        // TODO(bunnei): Debug kernels track per-core tick counts. Should we?
    }

    int64_t GetCpuTime() const
    {
        return m_cpu_time;
    }

    int32_t GetActiveCore() const
    {
        return m_core_id;
    }

    void SetActiveCore(int32_t core)
    {
        m_core_id = core;
    }

    int32_t GetCurrentCore() const
    {
        return m_current_core_id;
    }

    void SetCurrentCore(int32_t core)
    {
        m_current_core_id = core;
    }

    KProcess * GetOwnerKProcess() const
    {
        return m_parent;
    }

    IKernelProcess * GetOwnerProcess() const override;

    bool IsUserThread() const
    {
        return m_parent != nullptr;
    }

    std::span<KSynchronizationObject *> GetSynchronizationObjectBuffer()
    {
        return m_sync_object_buffer.sync_objects;
    }

    std::span<Handle> GetHandleBuffer()
    {
        return {m_sync_object_buffer.handles.data() + Svc::ArgumentHandleCountMax,
                Svc::ArgumentHandleCountMax};
    }

    uint16_t GetUserDisableCount() const;
    void SetInterruptFlag();
    void ClearInterruptFlag();

    KThread * GetLockOwner() const;

    const KAffinityMask & GetAffinityMask() const
    {
        return m_physical_affinity_mask;
    }

    Result GetCoreMask(int32_t * out_ideal_core, uint64_t * out_affinity_mask);

    Result GetPhysicalCoreMask(int32_t * out_ideal_core, uint64_t * out_affinity_mask);

    Result SetCoreMask(int32_t cpu_core_id, uint64_t v_affinity_mask);

    Result SetActivity(Svc::ThreadActivity activity);

    Result Sleep(int64_t timeout);

    int64_t GetYieldScheduleCount() const
    {
        return m_schedule_count;
    }

    void SetYieldScheduleCount(int64_t count)
    {
        m_schedule_count = count;
    }

    void WaitCancel();

    bool IsWaitCancelled() const
    {
        return m_wait_cancelled;
    }

    void ClearWaitCancelled()
    {
        m_wait_cancelled = false;
    }

    bool IsCancellable() const
    {
        return m_cancellable;
    }

    void SetCancellable()
    {
        m_cancellable = true;
    }

    void ClearCancellable()
    {
        m_cancellable = false;
    }

    uint32_t * GetLightSessionData() const
    {
        return m_light_ipc_data;
    }
    void SetLightSessionData(uint32_t * data)
    {
        m_light_ipc_data = data;
    }

    bool IsTerminationRequested() const
    {
        return m_termination_requested || GetRawState() == ThreadState::Terminated;
    }

    uint64_t GetId() const override
    {
        return this->GetThreadId();
    }

    bool IsInitialized() const override
    {
        return m_initialized;
    }

    uintptr_t GetPostDestroyArgument() const override
    {
        return reinterpret_cast<uintptr_t>(m_parent) | (m_resource_limit_release_hint ? 1 : 0);
    }

    void Finalize() override;

    bool IsSignaled() const override;

    void OnTimer();

    void DoWorkerTaskImpl();

    static void PostDestroy(uintptr_t arg);

    static Result InitializeDummyThread(KThread * thread, KProcess * owner);

    static Result InitializeMainThread(Core::System & system, KThread * thread, int32_t virt_core);

    static Result InitializeIdleThread(Core::System & system, KThread * thread, int32_t virt_core);

    static Result InitializeHighPriorityThread(Core::System & system, KThread * thread,
                                               KThreadFunction func, uintptr_t arg, int32_t virt_core);

    static Result InitializeUserThread(Core::System & system, KThread * thread, KThreadFunction func,
                                       uintptr_t arg, KProcessAddress user_stack_top, int32_t prio,
                                       int32_t virt_core, KProcess * owner);

    static Result InitializeServiceThread(Core::System & system, KThread * thread,
                                          std::function<void()> && thread_func, int32_t prio,
                                          int32_t virt_core, KProcess * owner);

public:
    struct StackParameters
    {
        uint8_t svc_permission[0x10];
        std::atomic<uint8_t> dpc_flags;
        uint8_t current_svc_id;
        bool is_calling_svc;
        bool is_in_exception_handler;
        bool is_pinned;
        int32_t disable_count;
        KThread * cur_thread;
    };

    StackParameters & GetStackParameters()
    {
        return m_stack_parameters;
    }

    const StackParameters & GetStackParameters() const
    {
        return m_stack_parameters;
    }

    class QueueEntry
    {
    public:
        constexpr QueueEntry() = default;

        constexpr void Initialize()
        {
            m_prev = nullptr;
            m_next = nullptr;
        }

        constexpr KThread * GetPrev() const
        {
            return m_prev;
        }
        constexpr KThread * GetNext() const
        {
            return m_next;
        }
        constexpr void SetPrev(KThread * thread)
        {
            m_prev = thread;
        }
        constexpr void SetNext(KThread * thread)
        {
            m_next = thread;
        }

    private:
        KThread * m_prev{};
        KThread * m_next{};
    };

    QueueEntry & GetPriorityQueueEntry(int32_t core)
    {
        return m_per_core_priority_queue_entry[core];
    }

    const QueueEntry & GetPriorityQueueEntry(int32_t core) const
    {
        return m_per_core_priority_queue_entry[core];
    }

    int32_t GetDisableDispatchCount() const
    {
        return this->GetStackParameters().disable_count;
    }

    void DisableDispatch()
    {
        ASSERT(GetCurrentThread(m_kernel).GetDisableDispatchCount() >= 0);
        this->GetStackParameters().disable_count++;
    }

    void EnableDispatch()
    {
        ASSERT(GetCurrentThread(m_kernel).GetDisableDispatchCount() > 0);
        this->GetStackParameters().disable_count--;
    }

    void Pin(int32_t current_core);

    void Unpin();

    void SetInExceptionHandler()
    {
        this->GetStackParameters().is_in_exception_handler = true;
    }

    void ClearInExceptionHandler()
    {
        this->GetStackParameters().is_in_exception_handler = false;
    }

    bool IsInExceptionHandler() const
    {
        return this->GetStackParameters().is_in_exception_handler;
    }

    void SetIsCallingSvc(uint32_t svc_id)
    {
        this->GetStackParameters().current_svc_id = static_cast<uint8_t>(svc_id);
        this->GetStackParameters().is_calling_svc = true;
    }

    void ClearIsCallingSvc()
    {
        this->GetStackParameters().is_calling_svc = false;
    }

    bool IsCallingSvc() const
    {
        return this->GetStackParameters().is_calling_svc;
    }

    uint8_t GetSvcId() const
    {
        return this->GetStackParameters().current_svc_id;
    }

    void RegisterDpc(DpcFlag flag)
    {
        this->GetStackParameters().dpc_flags |= static_cast<uint8_t>(flag);
    }

    void ClearDpc(DpcFlag flag)
    {
        this->GetStackParameters().dpc_flags = static_cast<uint8_t>(
            this->GetStackParameters().dpc_flags & ~static_cast<uint8_t>(flag));
    }

    uint8_t GetDpc() const
    {
        return this->GetStackParameters().dpc_flags;
    }

    bool HasDpc() const
    {
        return this->GetDpc() != 0;
    }

    void SetWaitReasonForDebugging(ThreadWaitReasonForDebugging reason)
    {
        m_wait_reason_for_debugging = reason;
    }

    ThreadWaitReasonForDebugging GetWaitReasonForDebugging() const
    {
        return m_wait_reason_for_debugging;
    }

    ThreadType GetThreadType() const
    {
        return m_thread_type;
    }

    bool IsDummyThread() const
    {
        return this->GetThreadType() == ThreadType::Dummy;
    }

    void AddWaiter(KThread * thread);

    void RemoveWaiter(KThread * thread);

    Result GetThreadContext3(CpuThreadContext * out);

    KThread * RemoveUserWaiterByKey(bool * out_has_waiters, KProcessAddress key)
    {
        return this->RemoveWaiterByKey(out_has_waiters, key, false);
    }

    KThread * RemoveKernelWaiterByKey(bool * out_has_waiters, KProcessAddress key)
    {
        return this->RemoveWaiterByKey(out_has_waiters, key, true);
    }

    /// The thread is where a save state can hold it: before an instruction, in a system call that
    /// can start again after a load (see KThread::ResumeSystemCall), or not started yet. The
    /// caller holds the scheduler lock.
    bool IsAtSaveStatePoint();

    /// A thread of the game without its state, which Serialize loads
    static KThread * CreateToLoad(Core::System & system, KProcess & owner);
    void Serialize(SaveState::Archive & ar);
    /// Starts a loaded thread. When it waited, it waits again. Else the stop point holds it.
    void StartLoaded();
    /// Suspends a loaded thread that the game had suspended. All the threads have to wait again
    /// before that.
    void FinishLoading();

    /// Calls the system call that a loaded thread waited in again. Runs on the thread itself.
    void ResumeSystemCall();

    /// The deadline of the wait that the system call starts again, or 0 for a new wait.
    int64_t TakeResumedDeadline()
    {
        return std::exchange(m_resumed.deadline, 0);
    }

    /// How a wait on a user space address goes on after a load. What the system call did before
    /// it waited is already in the guest memory, so it must not happen again.
    enum class ResumedWait : uint8_t
    {
        None,
        Waiting,
        /// The condition variable was signaled, but another thread holds the lock
        WaitingForLock,
    };
    ResumedWait TakeResumedWait()
    {
        return std::exchange(m_resumed.wait, ResumedWait::None);
    }

    /// Finds a user lock that still has waiters on this thread. Used by the abandoned lock
    /// handoff, see KConditionVariable::ReleaseAbandonedUserLocks.
    bool FindHeldUserLockKey(KProcessAddress * out_key);

    KProcessAddress GetAddressKey() const
    {
        return m_address_key;
    }

    uint32_t GetAddressKeyValue() const
    {
        return m_address_key_value;
    }

    bool GetIsKernelAddressKey() const
    {
        return m_is_kernel_address_key;
    }

    //! NB: intentional deviation from official kernel.
    //
    // Separate SetAddressKey into user and kernel versions
    // to cope with arbitrary host pointers making their way
    // into things.

    void SetUserAddressKey(KProcessAddress key, uint32_t val)
    {
        ASSERT(m_waiting_lock_info == nullptr);
        m_address_key = key;
        m_address_key_value = val;
        m_is_kernel_address_key = false;
    }

    void SetKernelAddressKey(KProcessAddress key)
    {
        ASSERT(m_waiting_lock_info == nullptr);
        m_address_key = key;
        m_is_kernel_address_key = true;
    }

    void ClearWaitQueue()
    {
        m_wait_queue = nullptr;
    }

    void BeginWait(KThreadQueue * queue);
    uint64_t GetWaitGeneration() const { return m_wait_generation; }
    void NotifyAvailable(KSynchronizationObject * signaled_object, Result wait_result);
    void EndWait(Result wait_result);
    void CancelWait(Result wait_result, bool cancel_timer_task);

    int32_t GetNumKernelWaiters() const
    {
        return m_num_kernel_waiters;
    }

    uint64_t GetConditionVariableKey() const
    {
        return m_condvar_key;
    }

    uint64_t GetAddressArbiterKey() const
    {
        return m_condvar_key;
    }

    // Dummy threads (used for HLE host threads) cannot wait based on the guest scheduler, and
    // therefore will not block on guest kernel synchronization primitives. These methods handle
    // blocking as needed.

    void RequestDummyThreadWait();
    void DummyThreadBeginWait();
    void DummyThreadEndWait();

    uintptr_t GetArgument() const
    {
        return m_argument;
    }

    KProcessAddress GetUserStackTop() const
    {
        return m_stack_top;
    }

public:
    NativeExecutionParameters & GetNativeExecutionParameters() override
    {
        return m_native_execution_parameters;
    }

private:
    KThread * RemoveWaiterByKey(bool * out_has_waiters, KProcessAddress key, bool is_kernel_address_key);

    static constexpr size_t PriorityInheritanceCountMax = 10;
    union SyncObjectBuffer
    {
        std::array<KSynchronizationObject *, Svc::ArgumentHandleCountMax> sync_objects{};
        std::array<Handle, Svc::ArgumentHandleCountMax * (sizeof(KSynchronizationObject *) / sizeof(Handle))> handles;
        constexpr SyncObjectBuffer()
        {
        }
    };
    static_assert(sizeof(SyncObjectBuffer::sync_objects) == sizeof(SyncObjectBuffer::handles));

    struct ConditionVariableComparator
    {
        struct RedBlackKeyType
        {
            uint64_t cv_key{};
            int32_t priority{};

            constexpr uint64_t GetConditionVariableKey() const
            {
                return cv_key;
            }

            constexpr int32_t GetPriority() const
            {
                return priority;
            }
        };

        template <typename T>
            requires(std::same_as<T, KThread> || std::same_as<T, RedBlackKeyType>)
        static constexpr int Compare(const T & lhs, const KThread & rhs)
        {
            const uint64_t l_key = lhs.GetConditionVariableKey();
            const uint64_t r_key = rhs.GetConditionVariableKey();

            if (l_key < r_key)
            {
                // Sort first by key
                return -1;
            }
            else if (l_key == r_key && lhs.GetPriority() < rhs.GetPriority())
            {
                // And then by priority.
                return -1;
            }
            else
            {
                return 1;
            }
        }
    };

    void AddWaiterImpl(KThread * thread);
    void RemoveWaiterImpl(KThread * thread);
    static void RestorePriority(KernelCore & kernel, KThread * thread);

    void StartTermination();
    void FinishTermination();

    void IncreaseBasePriority(int32_t priority);

    Result Initialize(KThreadFunction func, uintptr_t arg, KProcessAddress user_stack_top, int32_t prio, int32_t virt_core, KProcess * owner, ThreadType type);

    static Result InitializeThread(KThread * thread, KThreadFunction func, uintptr_t arg, KProcessAddress user_stack_top, int32_t prio, int32_t core, KProcess * owner, ThreadType type, std::function<void()> && init_func);

    // For core KThread implementation
    CpuThreadContext m_thread_context{};
    Common::IntrusiveListNode m_process_list_node;
    Common::IntrusiveRedBlackTreeNode m_condvar_arbiter_tree_node{};
    int32_t m_priority{};
    using ConditionVariableThreadTreeTraits = Common::IntrusiveRedBlackTreeMemberTraitsDeferredAssert<&KThread::m_condvar_arbiter_tree_node>;
    using ConditionVariableThreadTree = ConditionVariableThreadTreeTraits::TreeType<ConditionVariableComparator>;

private:
    struct LockWithPriorityInheritanceComparator
    {
        struct RedBlackKeyType
        {
            int32_t m_priority;

            constexpr int32_t GetPriority() const
            {
                return m_priority;
            }
        };

        template <typename T>
            requires(std::same_as<T, KThread> || std::same_as<T, RedBlackKeyType>)
        static constexpr int Compare(const T & lhs, const KThread & rhs)
        {
            if (lhs.GetPriority() < rhs.GetPriority())
            {
                // Sort by priority.
                return -1;
            }
            else
            {
                return 1;
            }
        }
    };
    static_assert(std::same_as<Common::RedBlackKeyType<LockWithPriorityInheritanceComparator, void>, LockWithPriorityInheritanceComparator::RedBlackKeyType>);

    using LockWithPriorityInheritanceThreadTreeTraits = Common::IntrusiveRedBlackTreeMemberTraitsDeferredAssert< &KThread::m_condvar_arbiter_tree_node>;
    using LockWithPriorityInheritanceThreadTree = ConditionVariableThreadTreeTraits::TreeType<LockWithPriorityInheritanceComparator>;

public:
    class LockWithPriorityInheritanceInfo : public KSlabAllocated<LockWithPriorityInheritanceInfo>, public Common::IntrusiveListBaseNode<LockWithPriorityInheritanceInfo>
    {
    public:
        explicit LockWithPriorityInheritanceInfo(KernelCore &)
        {
        }

        static LockWithPriorityInheritanceInfo * Create(KernelCore & kernel, KProcessAddress address_key, bool is_kernel_address_key)
        {
            // Create a new lock info.
            auto * new_lock = LockWithPriorityInheritanceInfo::Allocate(kernel);
            ASSERT(new_lock != nullptr);

            // Set the new lock's address key.
            new_lock->m_address_key = address_key;
            new_lock->m_is_kernel_address_key = is_kernel_address_key;

            return new_lock;
        }

        void SetOwner(KThread * new_owner)
        {
            // Set new owner.
            m_owner = new_owner;
        }

        void AddWaiter(KThread * waiter)
        {
            // Insert the waiter.
            m_tree.insert(*waiter);
            m_waiter_count++;

            waiter->SetWaitingLockInfo(this);
        }

        bool RemoveWaiter(KThread * waiter)
        {
            m_tree.erase(m_tree.iterator_to(*waiter));

            waiter->SetWaitingLockInfo(nullptr);

            return (--m_waiter_count) == 0;
        }

        KThread * GetHighestPriorityWaiter()
        {
            return std::addressof(m_tree.front());
        }
        const KThread * GetHighestPriorityWaiter() const
        {
            return std::addressof(m_tree.front());
        }

        LockWithPriorityInheritanceThreadTree & GetThreadTree()
        {
            return m_tree;
        }
        const LockWithPriorityInheritanceThreadTree & GetThreadTree() const
        {
            return m_tree;
        }

        KProcessAddress GetAddressKey() const
        {
            return m_address_key;
        }
        bool GetIsKernelAddressKey() const
        {
            return m_is_kernel_address_key;
        }
        KThread * GetOwner() const
        {
            return m_owner;
        }
        uint32_t GetWaiterCount() const
        {
            return m_waiter_count;
        }

    private:
        LockWithPriorityInheritanceThreadTree m_tree{};
        KProcessAddress m_address_key{};
        KThread * m_owner{};
        uint32_t m_waiter_count{};
        bool m_is_kernel_address_key{};
    };

    void SetWaitingLockInfo(LockWithPriorityInheritanceInfo * lock)
    {
        m_waiting_lock_info = lock;
    }

    LockWithPriorityInheritanceInfo * GetWaitingLockInfo()
    {
        return m_waiting_lock_info;
    }

    void AddHeldLock(LockWithPriorityInheritanceInfo * lock_info);
    LockWithPriorityInheritanceInfo * FindHeldLock(KProcessAddress address_key, bool is_kernel_address_key);

private:
    using LockWithPriorityInheritanceInfoList = Common::IntrusiveListBaseTraits<LockWithPriorityInheritanceInfo>::ListType;

    ConditionVariableThreadTree * m_condvar_tree{};
    uint64_t m_condvar_key{};
    uint64_t m_virtual_affinity_mask{};
    KAffinityMask m_physical_affinity_mask{};
    uint64_t m_thread_id{};
    std::atomic<int64_t> m_cpu_time{};
    KProcessAddress m_address_key{};
    KProcess * m_parent{};
    KVirtualAddress m_kernel_stack_top{};
    uint32_t * m_light_ipc_data{};
    KProcessAddress m_tls_address{};
    KLightLock m_activity_pause_lock;
    SyncObjectBuffer m_sync_object_buffer{};
    int64_t m_schedule_count{};
    int64_t m_last_scheduled_tick{};
    std::array<QueueEntry, Hardware::NUM_CPU_CORES> m_per_core_priority_queue_entry{};
    uint64_t m_wait_generation{}; // Protected by the scheduler lock.
    KThreadQueue * m_wait_queue{};
    LockWithPriorityInheritanceInfoList m_held_lock_info_list{};
    LockWithPriorityInheritanceInfo * m_waiting_lock_info{};
    WaiterList m_pinned_waiter_list{};
    uint32_t m_address_key_value{};
    uint32_t m_suspend_request_flags{};
    uint32_t m_suspend_allowed_flags{};
    int32_t m_synced_index{};
    Result m_wait_result{ResultSuccess};
    int32_t m_base_priority{};
    int32_t m_physical_ideal_core_id{};
    int32_t m_virtual_ideal_core_id{};
    int32_t m_num_kernel_waiters{};
    int32_t m_current_core_id{};
    int32_t m_core_id{};
    KAffinityMask m_original_physical_affinity_mask{};
    int32_t m_original_physical_ideal_core_id{};
    int32_t m_num_core_migration_disables{};
    std::atomic<ThreadState> m_thread_state{};
    std::atomic<bool> m_termination_requested{};
    bool m_wait_cancelled{};
    bool m_cancellable{};
    bool m_signaled{};
    bool m_initialized{};
    bool m_debug_attached{};
    int8_t m_priority_inheritance_count{};
    bool m_resource_limit_release_hint{};
    bool m_is_kernel_address_key{};
    StackParameters m_stack_parameters{};
    Common::SpinLock m_context_guard{};

    // For emulation
    std::shared_ptr<Common::Fiber> m_host_context{};
    ThreadType m_thread_type{};
    StepState m_step_state{};
    bool m_dummy_thread_runnable{true};
    std::mutex m_dummy_thread_mutex{};
    std::condition_variable m_dummy_thread_cv{};

    // For debugging
    std::vector<KSynchronizationObject *> m_wait_objects_for_debugging{};
    KProcessAddress m_mutex_wait_address_for_debugging{};
    ThreadWaitReasonForDebugging m_wait_reason_for_debugging{};
    uintptr_t m_argument{};
    KProcessAddress m_stack_top{};
    NativeExecutionParameters m_native_execution_parameters{};

    /// What a loaded thread still has to do. All zero for the others.
    struct ResumedState
    {
        ThreadState thread_state{};
        uint32_t suspend_flags{};
        bool is_in_svc{};
        uint8_t svc_id{};
        ResumedWait wait{};
        int64_t deadline{};

        void Serialize(Common::StateArchive & ar);
    };
    ResumedState m_resumed{};

public:
    using ConditionVariableThreadTreeType = ConditionVariableThreadTree;

    void SetConditionVariable(ConditionVariableThreadTree * tree, KProcessAddress address,
                              uint64_t cv_key, uint32_t value)
    {
        ASSERT(m_waiting_lock_info == nullptr);
        m_condvar_tree = tree;
        m_condvar_key = cv_key;
        m_address_key = address;
        m_address_key_value = value;
        m_is_kernel_address_key = false;
    }

    void ClearConditionVariable()
    {
        m_condvar_tree = nullptr;
    }

    bool IsWaitingForConditionVariable() const
    {
        return m_condvar_tree != nullptr;
    }

    void SetAddressArbiter(ConditionVariableThreadTree * tree, uint64_t address)
    {
        ASSERT(m_waiting_lock_info == nullptr);
        m_condvar_tree = tree;
        m_condvar_key = address;
    }

    void ClearAddressArbiter()
    {
        m_condvar_tree = nullptr;
    }

    bool IsWaitingForAddressArbiter() const
    {
        return m_condvar_tree != nullptr;
    }

    ConditionVariableThreadTree * GetConditionVariableTree() const
    {
        return m_condvar_tree;
    }
};

class KScopedDisableDispatch
{
public:
    explicit KScopedDisableDispatch(KernelCore & kernel) :
        m_kernel{kernel}
    {
        // If we are shutting down the kernel, none of this is relevant anymore.
        if (m_kernel.IsShuttingDown())
        {
            return;
        }
        GetCurrentThread(kernel).DisableDispatch();
    }

    ~KScopedDisableDispatch();

private:
    KernelCore & m_kernel;
};

inline void KTimerTask::OnTimer()
{
    static_cast<KThread *>(this)->OnTimer();
}

} // namespace Kernel
