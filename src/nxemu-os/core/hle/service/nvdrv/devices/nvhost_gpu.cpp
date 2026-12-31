// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <fmt/format.h>
#include "common/interface_pointer_def.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/assert_format.h"
#include "core/core.h"
#include "core/frame_step.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/ioctl_serialization.h"
#include "core/hle/service/nvdrv/devices/nvhost_gpu.h"
#include "core/hle/service/nvdrv/devices/switch2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/memory.h"
#include "os_settings.h"

namespace Tegra {

// Note that, traditionally, methods are treated as 4-byte addressable locations, and hence
// their numbers are written down multiplied by 4 in Docs. Here we are not multiply by 4.
// So the values you see in docs might be multiplied by 4.
// Register documentation:
// https://github.com/NVIDIA/open-gpu-doc/blob/ab27fc22db5de0d02a4cabe08e555663b62db4d4/classes/host/cla26f.h
//
// Register Description (approx):
// https://github.com/NVIDIA/open-gpu-doc/blob/ab27fc22db5de0d02a4cabe08e555663b62db4d4/manuals/volta/gv100/dev_pbdma.ref.txt
enum class BufferMethods : uint32_t {
    BindObject = 0x0,
    Illegal = 0x1,
    Nop = 0x2,
    SemaphoreAddressHigh = 0x4,
    SemaphoreAddressLow = 0x5,
    SemaphoreSequencePayload = 0x6,
    SemaphoreOperation = 0x7,
    NonStallInterrupt = 0x8,
    WrcacheFlush = 0x9,
    MemOpA = 0xA,
    MemOpB = 0xB,
    MemOpC = 0xC,
    MemOpD = 0xD,
    RefCnt = 0x14,
    SemaphoreAcquire = 0x1A,
    SemaphoreRelease = 0x1B,
    SyncpointPayload = 0x1C,
    SyncpointOperation = 0x1D,
    WaitForIdle = 0x1E,
    CRCCheck = 0x1F,
    Yield = 0x20,
    NonPullerMethods = 0x40,
};

inline CommandHeader BuildCommandHeader(BufferMethods method, uint32_t arg_count, SubmissionMode mode) {
    CommandHeader result{};
    result.method.Assign(static_cast<uint32_t>(method));
    result.arg_count.Assign(arg_count);
    result.mode.Assign(mode);
    return result;
}
} // namespace Tegra

namespace Tegra::Engines {

enum class FenceOperation : uint32_t {
    Acquire = 0,
    Increment = 1,
};

union FenceAction {
    uint32_t raw;
    BitField<0, 1, FenceOperation> op;
    BitField<8, 24, uint32_t> syncpoint_id;
};

} // namespace Tegra::Engines

namespace Service::Nvidia::Devices {
namespace {
Tegra::CommandHeader BuildFenceAction(Tegra::Engines::FenceOperation op, uint32_t syncpoint_id) {
    Tegra::Engines::FenceAction result{};
    result.op.Assign(op);
    result.syncpoint_id.Assign(syncpoint_id);
    return {result.raw};
}
} // namespace

nvhost_gpu::nvhost_gpu(Core::System& system_, EventInterface& events_interface_,
                       NvCore::Container& core_)
    : nvdevice{system_}, events_interface{events_interface_}, core{core_},
      syncpoint_manager{core_.GetSyncpointManager()}, nvmap{core.GetNvMapFile()},
      channel_state{system_.GetVideo().AllocateChannel()} {
    channel_syncpoint = syncpoint_manager.AllocateSyncpoint(false);
    sm_exception_breakpoint_int_report_event =
        events_interface.CreateEvent("GpuChannelSMExceptionBreakpointInt");
    sm_exception_breakpoint_pause_report_event =
        events_interface.CreateEvent("GpuChannelSMExceptionBreakpointPause");
    error_notifier_event = events_interface.CreateEvent("GpuChannelErrorNotifier");
}

nvhost_gpu::~nvhost_gpu() {
    events_interface.FreeEvent(sm_exception_breakpoint_int_report_event);
    events_interface.FreeEvent(sm_exception_breakpoint_pause_report_event);
    events_interface.FreeEvent(error_notifier_event);
    for (const auto& [id, event] : switch2_events) {
        events_interface.FreeEvent(event);
    }
    syncpoint_manager.FreeSyncpoint(channel_syncpoint);
}

NvResult nvhost_gpu::Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                            std::span<uint8_t> output) {
    switch (command.group) {
    case 0x0:
        switch (command.cmd) {
        case 0x3:
            return WrapFixed(this, &nvhost_gpu::GetWaitbase, input, output);
        default:
            break;
        }
        break;
    case 'H':
        switch (command.cmd) {
        case 0x1:
            return WrapFixed(this, &nvhost_gpu::SetNVMAPfd, input, output);
        case 0x3:
            return WrapFixed(this, &nvhost_gpu::ChannelSetTimeout, input, output);
        case 0x8:
            return WrapFixedVariable(this, &nvhost_gpu::SubmitGPFIFOBase1, input, output, fd, false);
        case 0x9:
            return WrapFixed(this, &nvhost_gpu::AllocateObjectContext, input, output);
        case 0xb:
            return WrapFixed(this, &nvhost_gpu::ZCullBind, input, output);
        case 0xc:
            return WrapFixed(this, &nvhost_gpu::SetErrorNotifier, input, output);
        case 0xd:
            return WrapFixed(this, &nvhost_gpu::SetChannelPriority, input, output);
        case 0x18:
            return WrapFixed(this, &nvhost_gpu::AllocGPFIFOEx, input, output, fd);
        case 0x1a:
            return WrapFixed(this, &nvhost_gpu::AllocGPFIFOEx2, input, output, fd);
        case 0x1b:
            return WrapFixedVariable(this, &nvhost_gpu::SubmitGPFIFOBase1, input, output, fd, true);
        case 0x1d:
            return WrapFixed(this, &nvhost_gpu::ChannelSetTimeslice, input, output);
        default:
            break;
        }
        break;
    case 'G':
        switch (command.cmd) {
        case 0x14:
            return WrapFixed(this, &nvhost_gpu::SetClientData, input, output);
        case 0x15:
            return WrapFixed(this, &nvhost_gpu::GetClientData, input, output);
        default:
            break;
        }
        break;
    }
    if (switch2_client) {
        return EchoSwitch2Ioctl("nvhost-gpu", command, input, output);
    }
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
};

NvResult nvhost_gpu::Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                            std::span<const uint8_t> inline_input, std::span<uint8_t> output) {
    switch (command.group) {
    case 'H':
        switch (command.cmd) {
        case 0x1b:
            return WrapFixedInlIn(this, &nvhost_gpu::SubmitGPFIFOBase2, input, inline_input,
                                  output);
        }
        break;
    }
    if (switch2_client) {
        return EchoSwitch2Ioctl("nvhost-gpu", command, input, output);
    }
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_gpu::Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                            std::span<uint8_t> output, std::span<uint8_t> inline_output) {
    if (switch2_client) {
        return EchoSwitch2Ioctl("nvhost-gpu", command, input, output, inline_output);
    }
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

void nvhost_gpu::OnOpen(NvCore::SessionId session_id, DeviceFD fd) {
    sessions[fd] = core.GetSessionReference(session_id);
    switch2_client = core.IsSwitch2Session(session_id);
}

void nvhost_gpu::OnClose(DeviceFD fd) {
    sessions.erase(fd);
    error_notifier_enabled = false;
}

NvResult nvhost_gpu::SetNVMAPfd(IoctlSetNvmapFD& params) {
    LOG_DEBUG(Service_NVDRV, "called, fd={}", params.nvmap_fd);

    nvmap_fd = params.nvmap_fd;
    return NvResult::Success;
}

NvResult nvhost_gpu::SetClientData(IoctlClientData& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    user_data = params.data;
    return NvResult::Success;
}

NvResult nvhost_gpu::GetClientData(IoctlClientData& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.data = user_data;
    return NvResult::Success;
}

NvResult nvhost_gpu::ZCullBind(IoctlZCullBind& params) {
    zcull_params = params;
    LOG_DEBUG(Service_NVDRV, "called, gpu_va={:X}, mode={:X}", zcull_params.gpu_va,
              zcull_params.mode);
    return NvResult::Success;
}

NvResult nvhost_gpu::SetErrorNotifier(IoctlSetErrorNotifier& params) {
    error_notifier_enabled = params.mem != 0;
    LOG_DEBUG(Service_NVDRV, "called, enabled={}, offset={:X}, size={:X}",
              error_notifier_enabled, params.offset, params.size);
    return NvResult::Success;
}

NvResult nvhost_gpu::SetChannelPriority(IoctlChannelSetPriority& params) {
    uint32_t timeslice{};
    switch (static_cast<ChannelPriority>(params.priority)) {
    case ChannelPriority::Low:
        timeslice = 1300;
        break;
    case ChannelPriority::Medium:
        timeslice = 2600;
        break;
    case ChannelPriority::High:
        timeslice = 5200;
        break;
    default:
        return NvResult::BadParameter;
    }

    channel_priority = params.priority;
    channel_timeslice = timeslice;
    LOG_DEBUG(Service_NVDRV, "called, priority={:X}, timeslice={}", channel_priority,
              channel_timeslice);
    return NvResult::Success;
}

NvResult nvhost_gpu::AllocGPFIFOEx(IoctlAllocGpfifoEx& params, DeviceFD fd) {
    LOG_DEBUG(Service_NVDRV,
              "called, num_entries={:X}, num_jobs={:X}, flags={:X}, reserved1={:X}, "
              "reserved2={:X}, reserved3={:X}",
              params.num_entries, params.num_jobs, params.flags, params.reserved[0],
              params.reserved[1], params.reserved[2]);

    if (channel_state->Initialized()) {
        LOG_DEBUG(Service_NVDRV, "Channel already initialized; returning AlreadyAllocated");
        return NvResult::AlreadyAllocated;
    }

    const auto session = GetSessionReference(fd);
    if (!session) return NvResult::InvalidState;
    const uint64_t program_id = session->process->GetProgramId();

    channel_state->Init(program_id);
    params.fence_out = syncpoint_manager.GetSyncpointFence(channel_syncpoint);

    return NvResult::Success;
}

NvResult nvhost_gpu::AllocGPFIFOEx2(IoctlAllocGpfifoEx& params, DeviceFD fd) {
    return AllocGPFIFOEx(params, fd);
}

NvResult nvhost_gpu::AllocateObjectContext(IoctlAllocObjCtx& params) {
    LOG_WARNING(Service_NVDRV, "(STUBBED) called, class_num={:X}, flags={:X}", params.class_num,
                params.flags);

    params.obj_id = 0x0;
    return NvResult::Success;
}

static boost::container::small_vector<Tegra::CommandHeader, 512> BuildWaitCommandList(
    NvFence fence) {
    return {
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointPayload, 1,
                                  Tegra::SubmissionMode::Increasing),
        {fence.value},
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointOperation, 1,
                                  Tegra::SubmissionMode::Increasing),
        BuildFenceAction(Tegra::Engines::FenceOperation::Acquire, fence.id),
    };
}

static boost::container::small_vector<Tegra::CommandHeader, 512> BuildIncrementCommandList(
    NvFence fence) {
    boost::container::small_vector<Tegra::CommandHeader, 512> result{
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointPayload, 1,
                                  Tegra::SubmissionMode::Increasing),
        {}};

    for (uint32_t count = 0; count < 2; ++count) {
        result.push_back(Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointOperation, 1,
                                                   Tegra::SubmissionMode::Increasing));
        result.push_back(
            BuildFenceAction(Tegra::Engines::FenceOperation::Increment, fence.id));
    }

    return result;
}

static boost::container::small_vector<Tegra::CommandHeader, 512> BuildIncrementWithWfiCommandList(
    NvFence fence) {
    boost::container::small_vector<Tegra::CommandHeader, 512> result{
        Tegra::BuildCommandHeader(Tegra::BufferMethods::WaitForIdle, 1,
                                  Tegra::SubmissionMode::Increasing),
        {}};
    auto increment_list{BuildIncrementCommandList(fence)};
    result.insert(result.end(), increment_list.begin(), increment_list.end());
    return result;
}

// Switch 2 pushbuffers signal completion with semaphore releases only, but the driver still raises the
// syncpoint max by the submission's increment value and waits for it.
static boost::container::small_vector<Tegra::CommandHeader, 512> BuildIncrementCountCommandList(
    NvFence fence, uint32_t count) {
    boost::container::small_vector<Tegra::CommandHeader, 512> result{
        Tegra::BuildCommandHeader(Tegra::BufferMethods::WaitForIdle, 1,
                                  Tegra::SubmissionMode::Increasing),
        {},
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointPayload, 1,
                                  Tegra::SubmissionMode::Increasing),
        {}};
    for (uint32_t i = 0; i < count; ++i) {
        result.push_back(Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointOperation, 1,
                                                   Tegra::SubmissionMode::Increasing));
        result.push_back(BuildFenceAction(Tegra::Engines::FenceOperation::Increment, fence.id));
    }
    return result;
}

NvResult nvhost_gpu::SubmitGPFIFOImpl(IoctlSubmitGpfifo& params, Tegra::CommandList&& entries) {
    LOG_TRACE(Service_NVDRV, "called, gpfifo={:X}, num_entries={:X}, flags={:X}", params.address,
              params.num_entries, params.flags.raw);

    IVideo & video = system.GetVideo();

    std::scoped_lock lock(channel_mutex);

    const auto bind_id = channel_state->BindId();

    auto& flags = params.flags;

    if (flags.fence_wait.Value()) {
        if (flags.increment_value.Value()) {
            return NvResult::BadParameter;
        }
        if (params.fence.id < 0 || static_cast<uint32_t>(params.fence.id) >= MaxSyncPoints) {
            return NvResult::BadParameter;
        }

        // A fence passed at decode still needs its acquire, which orders this work after the producer's
        if (!syncpoint_manager.IsFenceSignalled(params.fence) ||
            !video.IsSyncpointCompleted(params.fence.id, params.fence.value)) {
            Tegra::CommandList entries{ BuildWaitCommandList(params.fence) };
            video.PushGPUEntries(bind_id, (const uint64_t *)entries.command_lists.data(), (uint32_t)entries.command_lists.size(), (const uint32_t*)entries.prefetch_command_list.data(), (uint32_t)entries.prefetch_command_list.size());
        }
    }

    params.fence.id = channel_syncpoint;

    uint32_t increment{(flags.fence_increment.Value() != 0 ? 2 : 0) +
                  (flags.increment_value.Value() != 0 ? params.fence.value : 0)};
    params.fence.value = syncpoint_manager.IncrementSyncpointMaxExt(channel_syncpoint, increment);
    video.PushGPUEntries(bind_id, (const uint64_t*)entries.command_lists.data(), (uint32_t)entries.command_lists.size(), (const uint32_t*)entries.prefetch_command_list.data(), (uint32_t)entries.prefetch_command_list.size());
    if (switch2_client && !flags.fence_increment.Value() && increment != 0) {
        Tegra::CommandList increments{BuildIncrementCountCommandList(params.fence, increment)};
        video.PushGPUEntries(bind_id, (const uint64_t*)increments.command_lists.data(), (uint32_t)increments.command_lists.size(), (const uint32_t*)increments.prefetch_command_list.data(), (uint32_t)increments.prefetch_command_list.size());
    }
    if (increment != 0 && system.FrameStep().Active()) {
        system.FrameStep().OnGpuListSubmitted();
        const HostActionCallback on_completed = [](uint32_t, void * frame_step) {
            static_cast<Core::FrameStep *>(frame_step)->OnGpuListCompleted();
        };
        if (osSettings.patches_wait_for_gpu_fences.load(std::memory_order_relaxed)) {
            video.SyncpointRegisterCompletionAction(channel_syncpoint, params.fence.value, on_completed, 0, &system.FrameStep());
        } else {
            video.SyncpointRegisterGuestAction(channel_syncpoint, params.fence.value, on_completed, 0, &system.FrameStep());
        }
    }

    if (flags.fence_increment.Value()) {
        if (flags.suppress_wfi.Value()) {
            Tegra::CommandList entries{ BuildIncrementCommandList(params.fence) };
            video.PushGPUEntries(bind_id, (const uint64_t*)entries.command_lists.data(), (uint32_t)entries.command_lists.size(), (const uint32_t*)entries.prefetch_command_list.data(), (uint32_t)entries.prefetch_command_list.size());
        } else {
            Tegra::CommandList entries{ BuildIncrementWithWfiCommandList(params.fence) };
            video.PushGPUEntries(bind_id, (const uint64_t*)entries.command_lists.data(), (uint32_t)entries.command_lists.size(), (const uint32_t*)entries.prefetch_command_list.data(), (uint32_t)entries.prefetch_command_list.size());
        }
    }

    flags.raw = 0;

    return NvResult::Success;
}

std::shared_ptr<NvCore::Session> nvhost_gpu::GetSessionReference(DeviceFD fd) {
    const auto it = sessions.find(fd);
    if (it == sessions.end()) return nullptr;
    const auto session = it->second.lock();
    if (!session || !session->is_active.load(std::memory_order_acquire)) return nullptr;
    return session;
}

NvResult nvhost_gpu::SubmitGPFIFOBase1(IoctlSubmitGpfifo& params,
                                       std::span<Tegra::CommandListHeader> commands, DeviceFD fd,
                                       bool kickoff) {
    if (params.num_entries > commands.size()) {
        UNIMPLEMENTED();
        return NvResult::InvalidSize;
    }

    Tegra::CommandList entries(params.num_entries);
    if (kickoff) {
        const auto session = GetSessionReference(fd);
        if (!session) return NvResult::InvalidState;
        session->process->GetMemory().ReadBlock(params.address, entries.command_lists.data(),
                                               params.num_entries * sizeof(Tegra::CommandListHeader));
    } else {
        std::memcpy(entries.command_lists.data(), commands.data(),
                    params.num_entries * sizeof(Tegra::CommandListHeader));
    }

    return SubmitGPFIFOImpl(params, std::move(entries));
}

NvResult nvhost_gpu::SubmitGPFIFOBase2(IoctlSubmitGpfifo& params,
                                       std::span<const Tegra::CommandListHeader> commands) {
    if (params.num_entries > commands.size()) {
        UNIMPLEMENTED();
        return NvResult::InvalidSize;
    }

    Tegra::CommandList entries(params.num_entries);
    std::memcpy(entries.command_lists.data(), commands.data(),
                params.num_entries * sizeof(Tegra::CommandListHeader));
    return SubmitGPFIFOImpl(params, std::move(entries));
}

NvResult nvhost_gpu::GetWaitbase(IoctlGetWaitbase& params) {
    LOG_INFO(Service_NVDRV, "called, unknown=0x{:X}", params.unknown);

    params.value = 0; // Seems to be hard coded at 0
    return NvResult::Success;
}

NvResult nvhost_gpu::ChannelSetTimeout(IoctlChannelSetTimeout& params) {
    LOG_INFO(Service_NVDRV, "called, timeout=0x{:X}", params.timeout);

    channel_timeout = params.timeout;
    return NvResult::Success;
}

NvResult nvhost_gpu::ChannelSetTimeslice(IoctlSetTimeslice& params) {
    LOG_INFO(Service_NVDRV, "called, timeslice=0x{:X}", params.timeslice);

    if (params.timeslice < 1000 || params.timeslice > 50000) {
        return NvResult::BadParameter;
    }

    channel_timeslice = params.timeslice;
    return NvResult::Success;
}

Kernel::KEvent* nvhost_gpu::QueryEvent(uint32_t event_id) {
    switch (event_id) {
    case 1:
        return sm_exception_breakpoint_int_report_event;
    case 2:
        return sm_exception_breakpoint_pause_report_event;
    case 3:
        return error_notifier_event;
    default:
        if (switch2_client) {
            return Switch2Event(event_id);
        }
        LOG_CRITICAL(Service_NVDRV, "Unknown Ctrl GPU Event {}", event_id);
        return nullptr;
    }
}

// NVN multi-waits on channel event 7 together with its syncpoint events; nothing signals it.
Kernel::KEvent* nvhost_gpu::Switch2Event(uint32_t event_id) {
    Kernel::KEvent*& event = switch2_events[event_id];
    if (event == nullptr) {
        event = events_interface.CreateEvent(fmt::format("GpuChannelSwitch2Event{}", event_id));
    }
    return event;
}

} // namespace Service::Nvidia::Devices

template class InterfacePtr<IChannelState>;
