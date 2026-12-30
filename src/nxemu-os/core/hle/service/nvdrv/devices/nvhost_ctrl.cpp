// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <fmt/format.h>
#include "common/scope_exit.h"
#include <cstdint>
#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/core/syncpoint_stoppable_wait.h"
#include "core/hle/service/nvdrv/devices/ioctl_serialization.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/save_state/archive.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"

namespace Service::Nvidia::Devices {

nvhost_ctrl::nvhost_ctrl(Core::System& system_, EventInterface& events_interface_,
                         NvCore::Container& core_)
    : nvdevice{system_}, events_interface{events_interface_}, core{core_},
      syncpoint_manager{core_.GetSyncpointManager()} {}

nvhost_ctrl::~nvhost_ctrl() {
    // A wait still registered would run after this device is gone, writing its event's status
    // and signalling its freed KEvent: the syncpoint can still be incremented when the guest
    // closes this device during play. Deregistering waits for an action already running (actions
    // run under the syncpoint manager's lock). The video module outlives the OS services.
    for (auto& event : events) {
        if (event.wait_handle != 0) {
            system.GetVideo().DeregisterHostAction(event.assigned_syncpt, event.wait_handle);
            event.wait_handle = {};
        }
        if (!event.registered) {
            continue;
        }
        events_interface.FreeEvent(event.kevent);
    }
}

NvResult nvhost_ctrl::Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                             std::span<uint8_t> output) {
    switch (command.group) {
    case 0x0:
        switch (command.cmd) {
        case 0x14:
            return WrapFixed(this, &nvhost_ctrl::IocSyncptRead, input, output);
        case 0x15:
            return WrapFixed(this, &nvhost_ctrl::IocSyncptIncr, input, output);
        case 0x16:
            return WrapFixed(this, &nvhost_ctrl::IocSyncptWait, input, output);
        case 0x19:
            return WrapFixed(this, &nvhost_ctrl::IocSyncptWaitEx, input, output);
        case 0x1a:
            return WrapFixed(this, &nvhost_ctrl::IocSyncptReadMax, input, output);
        case 0x1b:
            return WrapFixed(this, &nvhost_ctrl::NvOsGetConfigU32, input, output);
        case 0x1c:
            return WrapFixed(this, &nvhost_ctrl::IocCtrlClearEventWait, input, output);
        case 0x1d:
            return WrapFixed(this, &nvhost_ctrl::IocCtrlEventWait, input, output, true);
        case 0x1e:
            return WrapFixed(this, &nvhost_ctrl::IocCtrlEventWait, input, output, false);
        case 0x1f:
            return WrapFixed(this, &nvhost_ctrl::IocCtrlEventRegister, input, output);
        case 0x20:
            return WrapFixed(this, &nvhost_ctrl::IocCtrlEventUnregister, input, output);
        case 0x21:
            return WrapFixed(this, &nvhost_ctrl::IocCtrlEventUnregisterBatch, input, output);
        }
        break;
    default:
        break;
    }

    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_ctrl::Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                             std::span<const uint8_t> inline_input, std::span<uint8_t> output) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_ctrl::Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                             std::span<uint8_t> output, std::span<uint8_t> inline_outpu) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

std::optional<SyncpointWaitParams> nvhost_ctrl::GetSyncpointWait(
    Ioctl command, std::span<const uint8_t> input) const {
    if (command.group != 0 || (command.cmd != 0x16 && command.cmd != 0x19)) {
        return std::nullopt;
    }

    // WAIT and WAITEX share this input prefix. Match WrapFixed's zero-filled short input.
    IocSyncptWaitParams params{};
    if (!input.empty()) {
        std::memcpy(&params, input.data(), std::min(input.size(), sizeof(params)));
    }
    if (params.id == 0 || params.id >= MaxSyncPoints) {
        return std::nullopt;
    }
    return SyncpointWaitParams{params.id, params.thresh, static_cast<uint32_t>(params.timeout)};
}

void nvhost_ctrl::OnOpen(NvCore::SessionId session_id, DeviceFD fd) {}

void nvhost_ctrl::OnClose(DeviceFD fd) {}

NvResult nvhost_ctrl::IocSyncptRead(IocSyncptReadParams& params) {
    if (params.id >= MaxSyncPoints) {
        LOG_WARNING(Service_NVDRV, "Invalid syncpoint id={} for READ", params.id);
        return NvResult::BadParameter;
    }

    params.value = syncpoint_manager.ReadSyncpointValue(params.id);
    return NvResult::Success;
}

NvResult nvhost_ctrl::IocSyncptIncr(IocSyncptIncrParams& params) {
    if (params.id >= MaxSyncPoints) {
        LOG_WARNING(Service_NVDRV, "Invalid syncpoint id={} for INCR", params.id);
        return NvResult::BadParameter;
    }

    syncpoint_manager.IncrementSyncpoint(params.id);
    return NvResult::Success;
}

NvResult nvhost_ctrl::IocSyncptWait(IocSyncptWaitParams& params) {
    if (params.id == 0 || params.id >= MaxSyncPoints) {
        LOG_WARNING(Service_NVDRV, "Invalid syncpoint id={} for WAIT", params.id);
        return NvResult::BadParameter;
    }

    const bool reached = syncpoint_manager.PollSyncpoint(params.id, params.thresh);
    return reached ? NvResult::Success : NvResult::Timeout;
}

NvResult nvhost_ctrl::IocSyncptWaitEx(IocSyncptWaitexParams& params) {
    if (params.id == 0 || params.id >= MaxSyncPoints) {
        LOG_WARNING(Service_NVDRV, "Invalid syncpoint id={} for WAITEX", params.id);
        return NvResult::BadParameter;
    }

    uint32_t value{};
    const bool reached = syncpoint_manager.PollSyncpoint(params.id, params.thresh, &value);
    params.value = value;
    return reached ? NvResult::Success : NvResult::Timeout;
}

NvResult nvhost_ctrl::IocSyncptReadMax(IocSyncptReadMaxParams& params) {
    if (params.id >= MaxSyncPoints) {
        LOG_WARNING(Service_NVDRV, "Invalid syncpoint id={} for READ_MAX", params.id);
        return NvResult::BadParameter;
    }

    params.value = syncpoint_manager.ReadSyncpointMaxValue(params.id);
    return NvResult::Success;
}

NvResult nvhost_ctrl::NvOsGetConfigU32(IocGetConfigParams& params) {
    LOG_TRACE(Service_NVDRV, "called, setting={}!{}", params.domain_str.data(),
              params.param_str.data());
    return NvResult::ConfigVarNotFound; // Returns error on production mode
}

NvResult nvhost_ctrl::IocCtrlEventWait(IocCtrlEventWaitParams& params, bool is_allocation) {
    LOG_DEBUG(Service_NVDRV, "syncpt_id={}, threshold={}, timeout={}, is_allocation={}",
              params.fence.id, params.fence.value, params.timeout, is_allocation);

    const uint32_t event_id = params.value.raw;
    if (!is_allocation && event_id >= MaxNvEvents) {
        return NvResult::BadParameter;
    }

    bool must_unmark_fail = !is_allocation;
    SCOPE_EXIT {
        if (must_unmark_fail) {
            // The lock taken below is released before this runs
            auto lock = NvEventsLock();
            events[event_id].fails = 0;
        }
    };

    const uint32_t fence_id = static_cast<uint32_t>(params.fence.id);

    if (fence_id >= MaxSyncPoints) {
        return NvResult::BadParameter;
    }

    if (params.fence.value == 0) {
        if (!syncpoint_manager.IsSyncpointAllocated(params.fence.id)) {
            LOG_WARNING(Service_NVDRV,
                        "Unallocated syncpt_id={}, threshold={}, timeout={}, is_allocation={}",
                        params.fence.id, params.fence.value, params.timeout, is_allocation);
        } else {
            params.value.raw = syncpoint_manager.ReadSyncpointMinValue(fence_id);
        }
        return NvResult::Success;
    }

    if (syncpoint_manager.IsFenceSignalled(params.fence)) {
        params.value.raw = syncpoint_manager.ReadSyncpointMinValue(fence_id);
        return NvResult::Success;
    }

    if (const auto new_value = syncpoint_manager.UpdateMin(fence_id);
        syncpoint_manager.IsFenceSignalled(params.fence)) {
        params.value.raw = new_value;
        return NvResult::Success;
    }

    const uint32_t target_value = params.fence.value;

    auto lock = NvEventsLock();

    uint32_t slot = [&]() {
        if (is_allocation) {
            params.value.raw = 0;
            return FindFreeNvEvent(fence_id);
        } else {
            return params.value.raw;
        }
    }();

    must_unmark_fail = false;

    const auto check_failing = [&]() -> std::optional<NvResult> {
        if (events[slot].fails > 2) {
            {
                auto lk = system.StallApplication();
                if (!NvCore::WaitForSyncpointUnlessStopped(system.GetVideo(), fence_id, target_value,
                                                           system.GetShutdownToken())) {
                    return NvResult::Timeout;
                }
                system.UnstallApplication();
            }
            params.value.raw = target_value;
            events[slot].fails = 0;
            return NvResult::Success;
        }
        return std::nullopt;
    };

    if (slot >= MaxNvEvents) {
        return NvResult::BadParameter;
    }

    if (params.timeout == 0) {
        if (const auto result = check_failing()) {
            return *result;
        }
        return NvResult::Timeout;
    }

    auto& event = events[slot];

    if (!event.registered) {
        return NvResult::BadParameter;
    }

    // The GPU thread wakes the guest before it leaves the signalling state, so the guest can
    // come back here first. That state is about to end, not a busy event.
    while (event.status.load(std::memory_order_acquire) == EventState::Signalling) {
        std::this_thread::yield();
    }

    if (event.IsBeingUsed()) {
        return NvResult::BadParameter;
    }

    if (const auto result = check_failing()) {
        return *result;
    }

    params.value.raw = 0;

    event.status.store(EventState::Waiting, std::memory_order_release);
    event.assigned_syncpt = fence_id;
    event.assigned_value = target_value;
    if (is_allocation) {
        params.value.syncpoint_id_for_allocation.Assign(static_cast<uint16_t>(fence_id));
        params.value.event_allocated.Assign(1);
    } else {
        params.value.syncpoint_id.Assign(fence_id);
    }
    params.value.raw |= slot;
    event.wait_handle = system.GetVideo().HostSyncpointRegisterAction(fence_id, target_value, HostActionCallback, slot, this);
    return NvResult::Timeout;
}

NvResult nvhost_ctrl::FreeEvent(uint32_t slot) {
    if (slot >= MaxNvEvents) {
        return NvResult::BadParameter;
    }

    auto& event = events[slot];

    if (!event.registered) {
        return NvResult::Success;
    }

    if (event.IsBeingUsed()) {
        return NvResult::Busy;
    }

    FreeNvEvent(slot);
    return NvResult::Success;
}

NvResult nvhost_ctrl::IocCtrlEventRegister(IocCtrlEventRegisterParams& params) {
    const uint32_t event_id = params.user_event_id;
    LOG_DEBUG(Service_NVDRV, " called, user_event_id: {:X}", event_id);
    if (event_id >= MaxNvEvents) {
        return NvResult::BadParameter;
    }

    auto lock = NvEventsLock();

    if (events[event_id].registered) {
        const auto result = FreeEvent(event_id);
        if (result != NvResult::Success) {
            return result;
        }
    }
    CreateNvEvent(event_id);
    return NvResult::Success;
}

NvResult nvhost_ctrl::IocCtrlEventUnregister(IocCtrlEventUnregisterParams& params) {
    const uint32_t event_id = params.user_event_id & 0x00FF;
    LOG_DEBUG(Service_NVDRV, " called, user_event_id: {:X}", event_id);

    auto lock = NvEventsLock();
    return FreeEvent(event_id);
}

NvResult nvhost_ctrl::IocCtrlEventUnregisterBatch(IocCtrlEventUnregisterBatchParams& params) {
    uint64_t event_mask = params.user_events;
    LOG_DEBUG(Service_NVDRV, " called, event_mask: {:X}", event_mask);

    auto lock = NvEventsLock();
    while (event_mask != 0) {
        const uint64_t event_id = std::countr_zero(event_mask);
        event_mask &= ~(1ULL << event_id);
        const NvResult result = FreeEvent(static_cast<uint32_t>(event_id));
        if (result != NvResult::Success) {
            return result;
        }
    }
    return NvResult::Success;
}

NvResult nvhost_ctrl::IocCtrlClearEventWait(IocCtrlEventClearParams& params) {
    uint32_t event_id = params.event_id.slot;
    LOG_DEBUG(Service_NVDRV, "called, event_id: {:X}", event_id);

    if (event_id >= MaxNvEvents) {
        return NvResult::BadParameter;
    }

    auto lock = NvEventsLock();

    auto& event = events[event_id];
    if (!event.registered) {
        // No KEvent to clear
        return NvResult::BadParameter;
    }
    const EventState previous =
        event.status.exchange(EventState::Cancelling, std::memory_order_acq_rel);
    // Deregister whatever the state was: a callback that already moved the event to Signalling
    // may still be running, and returning before it ends would let a new wait reuse the slot and
    // the old callback's last store mark it Signalled. Deregistering waits for it.
    if (event.wait_handle != 0) {
        system.GetVideo().DeregisterHostAction(event.assigned_syncpt, event.wait_handle);
        event.wait_handle = {};
    }
    if (previous == EventState::Waiting) {
        syncpoint_manager.UpdateMin(event.assigned_syncpt);
    }
    event.fails++;
    event.status.store(EventState::Cancelled, std::memory_order_release);
    event.kevent->Clear();

    return NvResult::Success;
}

Kernel::KEvent* nvhost_ctrl::QueryEvent(uint32_t event_id) {
    const auto desired_event = SyncpointEventValue{.raw = event_id};

    const bool allocated = desired_event.event_allocated.Value() != 0;
    const uint32_t slot{allocated ? desired_event.partial_slot.Value()
                             : static_cast<uint32_t>(desired_event.slot)};
    if (slot >= MaxNvEvents) {
        ASSERT(false);
        return nullptr;
    }

    const uint32_t syncpoint_id{allocated ? desired_event.syncpoint_id_for_allocation.Value()
                                     : desired_event.syncpoint_id.Value()};

    auto lock = NvEventsLock();

    auto& event = events[slot];
    if (event.registered && event.assigned_syncpt == syncpoint_id) {
        ASSERT(event.kevent);
        return event.kevent;
    }
    // Is this possible in hardware?
    ASSERT_MSG(false, "Slot:{}, SyncpointID:{}, requested", slot, syncpoint_id);
    return nullptr;
}

std::unique_lock<std::mutex> nvhost_ctrl::NvEventsLock() {
    return std::unique_lock<std::mutex>(events_mutex);
}

void nvhost_ctrl::CreateNvEvent(uint32_t event_id) {
    auto& event = events[event_id];
    ASSERT(!event.kevent);
    ASSERT(!event.registered);
    ASSERT(!event.IsBeingUsed());
    event.kevent = events_interface.CreateEvent(fmt::format("NVCTRL::NvEvent_{}", event_id));
    event.status = EventState::Available;
    event.registered = true;
    const uint64_t mask = 1ULL << event_id;
    event.fails = 0;
    events_mask |= mask;
    event.assigned_syncpt = 0;
}

void nvhost_ctrl::FreeNvEvent(uint32_t event_id) {
    auto& event = events[event_id];
    ASSERT(event.kevent);
    ASSERT(event.registered);
    ASSERT(!event.IsBeingUsed());
    events_interface.FreeEvent(event.kevent);
    event.kevent = nullptr;
    event.status = EventState::Available;
    event.registered = false;
    const uint64_t mask = ~(1ULL << event_id);
    events_mask &= mask;
}

uint32_t nvhost_ctrl::FindFreeNvEvent(uint32_t syncpoint_id) {
    uint32_t slot{MaxNvEvents};
    uint32_t free_slot{MaxNvEvents};
    for (uint32_t i = 0; i < MaxNvEvents; i++) {
        auto& event = events[i];
        if (event.registered) {
            if (!event.IsBeingUsed()) {
                slot = i;
                if (event.assigned_syncpt == syncpoint_id) {
                    return slot;
                }
            }
        } else if (free_slot == MaxNvEvents) {
            free_slot = i;
        }
    }
    if (free_slot < MaxNvEvents) {
        CreateNvEvent(free_slot);
        return free_slot;
    }

    if (slot < MaxNvEvents) {
        return slot;
    }

    LOG_CRITICAL(Service_NVDRV, "Failed to allocate an event");
    return 0;
}

void nvhost_ctrl::HostActionCallback(uint32_t slot, void * userData)
{
    nvhost_ctrl & impl = *((nvhost_ctrl*)userData);
    auto& event_ = impl.events[slot];
    if (event_.status.exchange(EventState::Signalling, std::memory_order_acq_rel) ==
        EventState::Waiting) {
        event_.kevent->Signal();
    }
    event_.status.store(EventState::Signalled, std::memory_order_release);
}

void nvhost_ctrl::Serialize(SaveState::Archive& ar) {
    std::unique_lock<std::mutex> lock = NvEventsLock();
    for (uint32_t slot = 0; slot < MaxNvEvents; ++slot) {
        InternalEvent& event = events[slot];
        bool registered = event.registered;
        ar(registered);
        if (!registered) {
            continue;
        }
        if (ar.IsLoading()) {
            CreateNvEvent(slot);
        }
        ar.Own(*event.kevent);
        ar(event.status, event.fails, event.assigned_syncpt, event.assigned_value);
        if (ar.IsLoading() && event.status == EventState::Waiting) {
            event.wait_handle = system.GetVideo().HostSyncpointRegisterAction(
                event.assigned_syncpt, event.assigned_value, HostActionCallback, slot, this);
        }
    }
}

} // namespace Service::Nvidia::Devices
