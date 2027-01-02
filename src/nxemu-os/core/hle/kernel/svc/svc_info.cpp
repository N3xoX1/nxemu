// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/svc.h"
#include "module_common/log.h"

namespace Kernel::Svc {

/// Gets system/memory information for the current process
Result GetInfo(Core::System& system, uint64_t* result, InfoType info_id_type, Handle handle,
               uint64_t info_sub_id) {
    LOG_TRACE(Kernel_SVC, "called info_id=0x{:X}, info_sub_id=0x{:X}, handle=0x{:08X}",
              info_id_type, info_sub_id, handle);

    uint32_t info_id = static_cast<uint32_t>(info_id_type);

    switch (info_id_type) {
    case InfoType::CoreMask:
    case InfoType::PriorityMask:
    case InfoType::AliasRegionAddress:
    case InfoType::AliasRegionSize:
    case InfoType::HeapRegionAddress:
    case InfoType::HeapRegionSize:
    case InfoType::AslrRegionAddress:
    case InfoType::AslrRegionSize:
    case InfoType::StackRegionAddress:
    case InfoType::StackRegionSize:
    case InfoType::TotalMemorySize:
    case InfoType::UsedMemorySize:
    case InfoType::SystemResourceSizeTotal:
    case InfoType::SystemResourceSizeUsed:
    case InfoType::ProgramId:
    case InfoType::UserExceptionContextAddress:
    case InfoType::TotalNonSystemMemorySize:
    case InfoType::UsedNonSystemMemorySize:
    case InfoType::IsApplication:
    case InfoType::FreeThreadCount:
    case InfoType::AliasRegionExtraSize:
    case InfoType::AddressSpaceSize:
    case InfoType::ShadowStackRegionAddress:
    case InfoType::ShadowStackRegionSize:
    {
        R_UNLESS(info_sub_id == 0, ResultInvalidEnumValue);

        const auto& handle_table = GetCurrentProcess(system.Kernel()).GetHandleTable();
        KScopedAutoObject process = handle_table.GetObject<KProcess>(handle);
        R_UNLESS(process.IsNotNull(), ResultInvalidHandle);

        switch (info_id_type) {
        case InfoType::CoreMask:
            *result = process->GetCoreMask();
            R_SUCCEED();

        case InfoType::PriorityMask:
            *result = process->GetPriorityMask();
            R_SUCCEED();

        case InfoType::AliasRegionAddress:
            *result = process->GetKPageTable().GetAliasRegionStart().GetValue();
            R_SUCCEED();

        case InfoType::AliasRegionSize:
            *result = process->GetKPageTable().GetAliasRegionSize();
            R_SUCCEED();

        case InfoType::HeapRegionAddress:
            *result = process->GetKPageTable().GetHeapRegionStart().GetValue();
            R_SUCCEED();

        case InfoType::HeapRegionSize:
            *result = process->GetKPageTable().GetHeapRegionSize();
            R_SUCCEED();

        case InfoType::AslrRegionAddress:
            *result = process->GetKPageTable().GetAliasCodeRegionStart().GetValue();
            R_SUCCEED();

        case InfoType::AslrRegionSize:
            *result = process->GetKPageTable().GetAliasCodeRegionSize();
            R_SUCCEED();

        case InfoType::StackRegionAddress:
            *result = process->GetKPageTable().GetStackRegionStart().GetValue();
            R_SUCCEED();

        case InfoType::StackRegionSize:
            *result = process->GetKPageTable().GetStackRegionSize();
            R_SUCCEED();

        case InfoType::TotalMemorySize:
            *result = process->GetTotalUserPhysicalMemorySize();
            R_SUCCEED();

        case InfoType::UsedMemorySize:
            *result = process->GetUsedUserPhysicalMemorySize();
            R_SUCCEED();

        case InfoType::SystemResourceSizeTotal:
            *result = process->GetTotalSystemResourceSize();
            R_SUCCEED();

        case InfoType::SystemResourceSizeUsed:
            *result = process->GetUsedSystemResourceSize();
            R_SUCCEED();

        case InfoType::ProgramId:
            *result = process->GetProgramId();
            R_SUCCEED();

        case InfoType::UserExceptionContextAddress:
            *result = process->GetProcessLocalRegionAddress().GetValue();
            R_SUCCEED();

        case InfoType::TotalNonSystemMemorySize:
            *result = process->GetTotalNonSystemUserPhysicalMemorySize();
            R_SUCCEED();

        case InfoType::UsedNonSystemMemorySize:
            *result = process->GetUsedNonSystemUserPhysicalMemorySize();
            R_SUCCEED();

        case InfoType::IsApplication:
            *result = process->IsApplication();
            R_SUCCEED();

        case InfoType::FreeThreadCount:
            if (KResourceLimit* resource_limit = process->GetResourceLimit();
                resource_limit != nullptr) {
                const auto current_value =
                    resource_limit->GetCurrentValue(Svc::LimitableResource::ThreadCountMax);
                const auto limit_value =
                    resource_limit->GetLimitValue(Svc::LimitableResource::ThreadCountMax);
                *result = limit_value - current_value;
            } else {
                *result = 0;
            }
            R_SUCCEED();
        case InfoType::AliasRegionExtraSize:
            *result = 0;
            R_SUCCEED();

        // Firmware 23.0.0+ (applets built with the 23 SDK query these).
        case InfoType::AddressSpaceSize:
            *result = process->GetKPageTable().GetAddressSpaceSize();
            R_SUCCEED();

        // No shadow stack is emulated, so report an empty region.
        case InfoType::ShadowStackRegionAddress:
        case InfoType::ShadowStackRegionSize:
            *result = 0;
            R_SUCCEED();

        default:
            break;
        }

        LOG_ERROR(Kernel_SVC, "Unimplemented svcGetInfo id=0x{:016X}", info_id);
        R_THROW(ResultInvalidEnumValue);
    }

    case InfoType::RemoteRegionAddress:
    case InfoType::RemoteRegionSize:
    case InfoType::RemoteMemorySize:
    case InfoType::RemoteMemoryUsageMax:
    case InfoType::AllocateAlignment:
    {
        KProcess & current_process = GetCurrentProcess(system.Kernel());
        if (!current_process.SupportsRemoteMemory())
        {
            LOG_ERROR(Kernel_SVC, "Unimplemented svcGetInfo id=0x{:016X}", info_id);
            R_THROW(ResultInvalidEnumValue);
        }
        R_UNLESS(info_sub_id == 0, ResultInvalidEnumValue);

        KScopedAutoObject<KProcess> process = current_process.GetHandleTable().GetObject<KProcess>(handle);
        R_UNLESS(process.IsNotNull(), ResultInvalidHandle);

        switch (info_id_type)
        {
        case InfoType::RemoteMemorySize:
            // A total, not the current use: nnSdk reports this minus RemoteMemoryUsageMax as free.
            *result = process->SupportsRemoteMemory() ? process->GetRemoteMemorySize() : 0;
            break;
        case InfoType::AllocateAlignment:
            *result = PageSize;
            break;
        default:
            // Nothing maps remote memory, so the process has no region for it and never used any.
            *result = 0;
            break;
        }
        R_SUCCEED();
    }

    case InfoType::DebuggerAttached:
        *result = 0;
        R_SUCCEED();

    case InfoType::ResourceLimit: {
        R_UNLESS(handle == 0, ResultInvalidHandle);
        R_UNLESS(info_sub_id == 0, ResultInvalidCombination);

        KProcess* const current_process = GetCurrentProcessPointer(system.Kernel());
        KHandleTable& handle_table = current_process->GetHandleTable();
        const auto resource_limit = current_process->GetResourceLimit();
        if (!resource_limit) {
            *result = Svc::InvalidHandle;
            // Yes, the kernel considers this a successful operation.
            R_SUCCEED();
        }

        Handle resource_handle{};
        R_TRY(handle_table.Add(std::addressof(resource_handle), resource_limit));

        *result = resource_handle;
        R_SUCCEED();
    }

    case InfoType::RandomEntropy:
        R_UNLESS(handle == 0, ResultInvalidHandle);
        R_UNLESS(info_sub_id < 4, ResultInvalidCombination);

        *result = GetCurrentProcess(system.Kernel()).GetRandomEntropy(info_sub_id);
        R_SUCCEED();

    case InfoType::InitialProcessIdRange:
        LOG_WARNING(Kernel_SVC,
                    "(STUBBED) Attempted to query privileged process id bounds, returned 0");
        *result = 0;
        R_SUCCEED();

    case InfoType::ThreadTickCount: {
        const uint64_t num_cpus = Hardware::EmulatedCoreCount();
        if (info_sub_id != 0xFFFFFFFFFFFFFFFF && info_sub_id >= num_cpus) {
            LOG_ERROR(Kernel_SVC, "Core count is out of range, expected {} but got {}", num_cpus,
                      info_sub_id);
            R_THROW(ResultInvalidCombination);
        }

        KScopedAutoObject thread = GetCurrentProcess(system.Kernel())
                                       .GetHandleTable()
                                       .GetObject<KThread>(static_cast<Handle>(handle));
        if (thread.IsNull()) {
            LOG_ERROR(Kernel_SVC, "Thread handle does not exist, handle=0x{:08X}",
                      static_cast<Handle>(handle));
            R_THROW(ResultInvalidHandle);
        }

        const auto& core_timing = system.CoreTiming();
        const auto& scheduler = *system.Kernel().CurrentScheduler();
        const auto* const current_thread = GetCurrentThreadPointer(system.Kernel());
        const bool same_thread = current_thread == thread.GetPointerUnsafe();

        const uint64_t prev_ctx_ticks = scheduler.GetLastContextSwitchTime();
        uint64_t out_ticks = 0;
        if (same_thread && info_sub_id == 0xFFFFFFFFFFFFFFFF) {
            const uint64_t thread_ticks = current_thread->GetCpuTime();

            out_ticks = thread_ticks + (core_timing.GetClockTicks() - prev_ctx_ticks);
        } else if (same_thread && info_sub_id == system.Kernel().CurrentPhysicalCoreIndex()) {
            out_ticks = core_timing.GetClockTicks() - prev_ctx_ticks;
        }

        *result = out_ticks;
        R_SUCCEED();
    }
    case InfoType::IdleTickCount: {
        // Verify the input handle is invalid.
        R_UNLESS(handle == InvalidHandle, ResultInvalidHandle);

        // Verify the requested core is valid.
        const bool core_valid =
            (info_sub_id == 0xFFFFFFFFFFFFFFFF) ||
            (info_sub_id == static_cast<uint64_t>(system.Kernel().CurrentPhysicalCoreIndex()));
        R_UNLESS(core_valid, ResultInvalidCombination);

        // Get the idle tick count.
        *result = system.Kernel().CurrentScheduler()->GetIdleThread()->GetCpuTime();
        R_SUCCEED();
    }
    case InfoType::MesosphereCurrentProcess: {
        // Verify the input handle is invalid.
        R_UNLESS(handle == InvalidHandle, ResultInvalidHandle);

        // Verify the sub-type is valid.
        R_UNLESS(info_sub_id == 0, ResultInvalidCombination);

        // Get the handle table.
        KProcess* current_process = GetCurrentProcessPointer(system.Kernel());
        KHandleTable& handle_table = current_process->GetHandleTable();

        // Get a new handle for the current process.
        Handle tmp;
        R_TRY(handle_table.Add(std::addressof(tmp), current_process));

        // Set the output.
        *result = tmp;

        // We succeeded.
        R_SUCCEED();
    }
    default:
        LOG_ERROR(Kernel_SVC, "Unimplemented svcGetInfo id=0x{:016X}", info_id);
        R_THROW(ResultInvalidEnumValue);
    }
}

Result GetSystemInfo(Core::System& system, uint64_t* out, SystemInfoType info_type, Handle handle,
                     uint64_t info_subtype) {
    const uint32_t info_id = static_cast<uint32_t>(info_type);

    R_UNLESS(info_id <= 2, ResultInvalidEnumValue);
    R_UNLESS(handle == 0, ResultInvalidHandle);

    if (info_id < 2) {
        R_UNLESS(info_subtype <= 3, ResultInvalidCombination);

        auto& memory_manager = system.Kernel().MemoryManager();
        const auto pool = static_cast<KMemoryManager::Pool>(info_subtype);

        switch (info_type) {
        case SystemInfoType::TotalPhysicalMemorySize:
            *out = memory_manager.GetSize(pool);
            break;
        case SystemInfoType::UsedPhysicalMemorySize:
            *out = memory_manager.GetSize(pool) - memory_manager.GetFreeSize(pool);
            break;
        default:
            R_THROW(ResultInvalidEnumValue);
        }
    } else {
        R_UNLESS(info_subtype <= 1, ResultInvalidCombination);

        constexpr uint64_t PrivilegedProcessLowestId = 1;
        constexpr uint64_t PrivilegedProcessHighestId = 8;

        switch (info_subtype) {
        case 0:
            *out = PrivilegedProcessLowestId;
            break;
        case 1:
            *out = PrivilegedProcessHighestId;
            break;
        default:
            R_THROW(ResultInvalidCombination);
        }
    }

    R_SUCCEED();
}

Result GetInfo64(Core::System& system, uint64_t* out, InfoType info_type, Handle handle,
                 uint64_t info_subtype) {
    R_RETURN(GetInfo(system, out, info_type, handle, info_subtype));
}

Result GetSystemInfo64(Core::System& system, uint64_t* out, SystemInfoType info_type, Handle handle,
                       uint64_t info_subtype) {
    R_RETURN(GetSystemInfo(system, out, info_type, handle, info_subtype));
}

Result GetInfo64From32(Core::System& system, uint64_t* out, InfoType info_type, Handle handle,
                       uint64_t info_subtype) {
    R_RETURN(GetInfo(system, out, info_type, handle, info_subtype));
}

Result GetSystemInfo64From32(Core::System& system, uint64_t* out, SystemInfoType info_type,
                             Handle handle, uint64_t info_subtype) {
    R_RETURN(GetSystemInfo(system, out, info_type, handle, info_subtype));
}

} // namespace Kernel::Svc
