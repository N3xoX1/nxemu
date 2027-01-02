// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <vector>

#include "common/scope_exit.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_affinity_mask.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/kernel/svc_types.h"
#include "core/hle/result.h"

#undef LOG_DEBUG
#undef LOG_TRACE
#define LOG_DEBUG(...)
#define LOG_TRACE(...)

static void Require(bool condition, const char * what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

namespace Core
{
class System;
}

namespace Kernel
{

class KProcess;

struct FakeHardwareTimer
{
    int64_t GetTick() const
    {
        return 0;
    }
};

class KernelCore
{
public:
    FakeHardwareTimer & HardwareTimer()
    {
        return m_hardware_timer;
    }

    KProcess * current_process{};

private:
    FakeHardwareTimer m_hardware_timer;
};

KProcess & GetCurrentProcess(KernelCore & kernel)
{
    return *kernel.current_process;
}

struct FakeLightLock
{
};

class KScopedLightLock
{
public:
    explicit KScopedLightLock(FakeLightLock &)
    {
    }
};

class KScopedResourceReservation
{
public:
    KScopedResourceReservation(KProcess *, Svc::LimitableResource, int64_t, int64_t)
    {
    }

    bool Succeeded() const
    {
        return true;
    }

    void Commit()
    {
    }
};

struct FakeTlsAddress
{
    uint64_t GetValue() const
    {
        return 0;
    }
};

// The core handling of KThread::Initialize and KThread::SetCoreMask: virtual cores are kept for the
// program to read back, and the scheduler only sees the physical cores they map to.
class KThread
{
public:
    static KThread * Create(KernelCore &);

    static Result InitializeUserThread(Core::System &, KThread * thread, uint64_t, uint64_t, uint64_t, int32_t, int32_t virt_core, KProcess * owner);

    static void Register(KernelCore &, KThread *)
    {
    }

    void Close()
    {
    }

    void CloneFpuStatus()
    {
    }

    FakeTlsAddress GetTlsAddress() const
    {
        return {};
    }

    Result GetCoreMask(int32_t * out_ideal_core, uint64_t * out_affinity_mask) const
    {
        *out_ideal_core = m_virtual_ideal_core_id;
        *out_affinity_mask = m_virtual_affinity_mask;
        R_SUCCEED();
    }

    Result SetCoreMask(int32_t core_id, uint64_t v_affinity_mask)
    {
        if (core_id == Svc::IdealCoreNoUpdate)
        {
            core_id = m_virtual_ideal_core_id;
            R_UNLESS(((1ULL << core_id) & v_affinity_mask) != 0, ResultInvalidCombination);
        }
        SetCores(core_id, v_affinity_mask);
        R_SUCCEED();
    }

    bool RunsOnAnEmulatedCore() const
    {
        const bool ideal_core_runs = m_physical_ideal_core_id < 0 || m_physical_affinity_mask.GetAffinity(m_physical_ideal_core_id);
        return m_physical_affinity_mask.GetAffinityMask() != 0 && ideal_core_runs;
    }

private:
    void SetCores(int32_t virtual_ideal_core, uint64_t virtual_affinity_mask)
    {
        m_virtual_ideal_core_id = virtual_ideal_core;
        m_virtual_affinity_mask = virtual_affinity_mask;
        m_physical_ideal_core_id = virtual_ideal_core >= 0 ? Hardware::VirtualToPhysicalCore(virtual_ideal_core) : virtual_ideal_core;
        m_physical_affinity_mask.SetAffinityMask(Hardware::ConvertVirtualCoreMaskToPhysical(virtual_affinity_mask));
    }

    int32_t m_virtual_ideal_core_id{};
    uint64_t m_virtual_affinity_mask{};
    int32_t m_physical_ideal_core_id{};
    KAffinityMask m_physical_affinity_mask;
};

std::deque<KThread> g_threads;

KThread * KThread::Create(KernelCore &)
{
    return std::addressof(g_threads.emplace_back());
}

template <typename T>
class KScopedAutoObject
{
public:
    KScopedAutoObject(T * object) :
        m_object(object)
    {
    }

    bool IsNotNull() const
    {
        return m_object != nullptr;
    }

    T * operator->() const
    {
        return m_object;
    }

private:
    T * m_object;
};

class FakeHandleTable
{
public:
    Result Add(Svc::Handle * out_handle, KThread * thread)
    {
        *out_handle = FirstHandle + static_cast<Svc::Handle>(m_threads.size());
        m_threads.push_back(thread);
        R_SUCCEED();
    }

    template <typename T>
    KScopedAutoObject<T> GetObject(Svc::Handle handle) const
    {
        const size_t index = handle - FirstHandle;
        return KScopedAutoObject<T>(index < m_threads.size() ? m_threads[index] : nullptr);
    }

private:
    static constexpr Svc::Handle FirstHandle = 0x8000;

    std::vector<KThread *> m_threads;
};

struct FakeMemory
{
    void Write32(uint64_t, uint32_t)
    {
    }
};

class KProcess
{
public:
    KProcess(uint64_t core_mask, int32_t ideal_core_id) :
        m_core_mask(core_mask),
        m_ideal_core_id(ideal_core_id)
    {
    }

    uint64_t GetCoreMask() const
    {
        return m_core_mask;
    }

    int32_t GetIdealCoreId() const
    {
        return m_ideal_core_id;
    }

    bool CheckThreadPriority(int32_t) const
    {
        return true;
    }

    FakeLightLock & GetStateLock()
    {
        return m_state_lock;
    }

    FakeHandleTable & GetHandleTable()
    {
        return m_handle_table;
    }

    FakeMemory & GetMemory()
    {
        return m_memory;
    }

private:
    uint64_t m_core_mask;
    int32_t m_ideal_core_id;
    FakeLightLock m_state_lock;
    FakeHandleTable m_handle_table;
    FakeMemory m_memory;
};

Result KThread::InitializeUserThread(Core::System &, KThread * thread, uint64_t, uint64_t, uint64_t, int32_t, int32_t virt_core, KProcess * owner)
{
    Require(0 <= virt_core && virt_core < static_cast<int32_t>(Hardware::NumVirtualCores), "a thread is only created on a virtual core");
    Require((owner->GetCoreMask() & (1ULL << virt_core)) != 0, "a thread is only created on a core of its process");
    thread->SetCores(virt_core, 1ULL << virt_core);
    R_SUCCEED();
}

} // namespace Kernel

namespace Core
{

class System
{
public:
    Kernel::KernelCore & Kernel()
    {
        return m_kernel;
    }

private:
    Kernel::KernelCore m_kernel;
};

} // namespace Core

namespace Kernel::Svc
{
namespace
{
#include "valid_virtual_core_id.inc"
}

#include "thread_core_svcs.inc"
} // namespace Kernel::Svc

namespace
{

using Kernel::Svc::Handle;

constexpr uint64_t FourCoreMask = 0b001111;
constexpr uint64_t SixCoreMask = 0b111111;
constexpr int32_t UserThreadPriority = 44;

class Program
{
public:
    Program(uint64_t core_mask, int32_t ideal_core_id) :
        m_process(core_mask, ideal_core_id)
    {
        m_system.Kernel().current_process = std::addressof(m_process);
    }

    Result CreateThread(int32_t core_id, Handle * out_handle)
    {
        return Kernel::Svc::CreateThread(m_system, out_handle, 0, 0, 0, UserThreadPriority, core_id);
    }

    Result SetThreadCoreMask(Handle handle, int32_t core_id, uint64_t affinity_mask)
    {
        return Kernel::Svc::SetThreadCoreMask(m_system, handle, core_id, affinity_mask);
    }

    void RequireCoreMask(Handle handle, int32_t ideal_core, uint64_t affinity_mask, const char * what)
    {
        int32_t read_ideal_core = 0;
        uint64_t read_affinity_mask = 0;
        Require(Kernel::Svc::GetThreadCoreMask(m_system, &read_ideal_core, &read_affinity_mask, handle) == ResultSuccess, "GetThreadCoreMask succeeds");
        Require(read_ideal_core == ideal_core && read_affinity_mask == affinity_mask, what);
        Kernel::KScopedAutoObject<Kernel::KThread> thread = m_process.GetHandleTable().GetObject<Kernel::KThread>(handle);
        Require(thread->RunsOnAnEmulatedCore(), "the thread can run on one of the emulated cores");
    }

private:
    Kernel::KProcess m_process;
    Core::System m_system;
};

void TestThreadsCanBeCreatedOnCores4And5()
{
    Program program(SixCoreMask, 0);
    for (int32_t core = 4; core <= 5; ++core)
    {
        Handle handle = 0;
        Require(program.CreateThread(core, &handle) == ResultSuccess, "a six-core program creates a thread on core 4 and 5");
        program.RequireCoreMask(handle, core, 1ULL << core, "a thread created on core 4 or 5 reads back that core");
    }
}

void TestProcessIdealCoreCanBeCore4()
{
    Program program(SixCoreMask, 4);
    Handle handle = 0;
    Require(program.CreateThread(Kernel::Svc::IdealCoreUseProcessValue, &handle) == ResultSuccess, "a thread is created on the process's ideal core 4");
    program.RequireCoreMask(handle, 4, 0b010000, "a thread on the process's ideal core reads back core 4");
}

void TestMasksWithCores4And5ReadBackAsSet()
{
    Program program(SixCoreMask, 0);
    Handle handle = 0;
    Require(program.CreateThread(0, &handle) == ResultSuccess, "a six-core program creates a thread on core 0");

    Require(program.SetThreadCoreMask(handle, 5, 0b110000) == ResultSuccess, "the ideal core can be set to core 5");
    program.RequireCoreMask(handle, 5, 0b110000, "core 5 and the mask of cores 4 and 5 read back as set");

    Require(program.SetThreadCoreMask(handle, Kernel::Svc::IdealCoreNoUpdate, SixCoreMask) == ResultSuccess, "the mask of all six cores can be set");
    program.RequireCoreMask(handle, 5, SixCoreMask, "the ideal core is kept and the six-core mask reads back");

    Require(program.SetThreadCoreMask(handle, Kernel::Svc::IdealCoreDontCare, 0b010000) == ResultSuccess, "a thread can be limited to core 4 without an ideal core");
    program.RequireCoreMask(handle, Kernel::Svc::IdealCoreDontCare, 0b010000, "the mask of core 4 reads back without an ideal core");

    Require(program.SetThreadCoreMask(handle, 4, 0b100000) == Kernel::ResultInvalidCombination, "the ideal core must be in the mask");
}

void TestCores4And5RunOnDifferentEmulatedCores()
{
    for (size_t core = 0; core < Hardware::EmulatedCoreCount(); ++core)
    {
        Require(Hardware::VirtualToPhysicalCore(core) == static_cast<int32_t>(core), "cores 0 to 3 run on the emulated core of the same number");
    }
    Require(Hardware::VirtualToPhysicalCore(4) != Hardware::VirtualToPhysicalCore(5), "threads pinned to cores 4 and 5 can run at the same time");
    Require(Hardware::VirtualToPhysicalCore(63) == 3, "core 63 runs on emulated core 3");
}

void TestTwoEmulatedCoresShareTheProgramCores()
{
    Hardware::SetEmulatedCoreCount(2);
    const int32_t expected[] = {0, 1, 0, 1, 0, 1};
    for (size_t core = 0; core < std::size(expected); ++core)
    {
        Require(Hardware::VirtualToPhysicalCore(core) == expected[core], "with two emulated cores, cores 0 to 5 take turns on them");
    }
    Require(Hardware::VirtualToPhysicalCore(63) == 1, "with two emulated cores, core 63 runs on the last one");
    Require(Hardware::ConvertVirtualCoreMaskToPhysical(SixCoreMask) == 0b11, "a six-core mask runs on both emulated cores");

    Kernel::KAffinityMask mask;
    mask.SetAll();
    Require(mask.GetAffinityMask() == 0b11, "a thread may run on every emulated core and no other");
    for (int32_t core = 0; core < static_cast<int32_t>(Hardware::MaxCoreCount); ++core)
    {
        Require(mask.GetAffinity(core) == (core < 2), "the scheduler can ask about every core it has room for");
    }
    Hardware::SetEmulatedCoreCount(Hardware::MaxCoreCount);
}

void TestFourCoreProgramKeepsTodaysChecks()
{
    Program program(FourCoreMask, 0);
    for (int32_t core = 0; core < 4; ++core)
    {
        Handle handle = 0;
        Require(program.CreateThread(core, &handle) == ResultSuccess, "a four-core program creates threads on cores 0 to 3");
        program.RequireCoreMask(handle, core, 1ULL << core, "a thread on cores 0 to 3 reads back its core");
    }

    const int32_t invalid_cores[] = {4, 5, 63, 64, -1, -3};
    for (int32_t core : invalid_cores)
    {
        Handle handle = 0;
        Require(program.CreateThread(core, &handle) == Kernel::ResultInvalidCoreId, "a four-core program cannot create a thread outside cores 0 to 3");
    }

    Handle handle = 0;
    Require(program.CreateThread(0, &handle) == ResultSuccess, "a four-core program creates a thread on core 0");
    Require(program.SetThreadCoreMask(handle, 0, 0b010001) == Kernel::ResultInvalidCoreId, "a four-core program cannot add core 4 to a mask");
    Require(program.SetThreadCoreMask(handle, 4, 0b010000) == Kernel::ResultInvalidCoreId, "a four-core program cannot move a thread to core 4");
    Require(program.SetThreadCoreMask(handle, 64, 0b000001) == Kernel::ResultInvalidCoreId, "core 64 does not exist");
    Require(program.SetThreadCoreMask(handle, 0, 0) == Kernel::ResultInvalidCombination, "a mask needs a core");
    Require(R_FAILED(program.SetThreadCoreMask(handle, 4, 0b000001)), "a four-core program cannot make core 4 its ideal core");
    program.RequireCoreMask(handle, 0, 0b000001, "failed calls leave the mask as it was");

    Require(program.SetThreadCoreMask(handle, 3, FourCoreMask) == ResultSuccess, "a four-core program can use all four cores");
    program.RequireCoreMask(handle, 3, FourCoreMask, "the four-core mask reads back as set");
}

} // namespace

int main()
{
    TestThreadsCanBeCreatedOnCores4And5();
    TestProcessIdealCoreCanBeCore4();
    TestMasksWithCores4And5ReadBackAsSet();
    TestCores4And5RunOnDifferentEmulatedCores();
    TestTwoEmulatedCoresShareTheProgramCores();
    TestFourCoreProgramKeepsTodaysChecks();
    std::puts("application cores: all tests passed");
    return 0;
}
