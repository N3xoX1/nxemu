// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <cstdint>
#include "core/core.h"
#include "core/core_timing.h"
#include "core/memory.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/six_axis/seven_six_axis.h"

namespace Service::HID {
SevenSixAxis::SevenSixAxis(Core::System& system_)
    : ControllerBase{system_.HIDCore()}, system{system_} {}

SevenSixAxis::~SevenSixAxis() = default;

void SevenSixAxis::OnInit() {}
void SevenSixAxis::OnRelease() {}

void SevenSixAxis::OnUpdate(const Core::Timing::CoreTiming& core_timing) {
    std::scoped_lock lock{transfer_memory_mutex};
    if (!IsControllerActivated() || transfer_memory == 0) {
        seven_sixaxis_lifo.buffer_count = 0;
        seven_sixaxis_lifo.buffer_tail = 0;
        return;
    }

    const auto& last_entry = seven_sixaxis_lifo.ReadCurrentEntry().state;
    next_seven_sixaxis_state.sampling_number = last_entry.sampling_number + 1;

    InputConsoleState console_state{};
    hid_core.Input().GetConsoleState(console_state);
    const InputConsoleMotion& motion_status = console_state.motion;
    last_global_timestamp = core_timing.GetGlobalTimeNs().count();

    // This value increments every time the switch goes to sleep
    next_seven_sixaxis_state.unknown = 1;
    next_seven_sixaxis_state.timestamp = last_global_timestamp - last_saved_timestamp;
    next_seven_sixaxis_state.accel = Common::Vec3f(motion_status.accel.x, motion_status.accel.y, motion_status.accel.z);
    next_seven_sixaxis_state.gyro = Common::Vec3f(motion_status.gyro.x, motion_status.gyro.y, motion_status.gyro.z);
    next_seven_sixaxis_state.quaternion = {
        {
            motion_status.quaternion[1],
            motion_status.quaternion[0],
            -motion_status.quaternion[3],
        },
        -motion_status.quaternion[2],
    };

    seven_sixaxis_lifo.WriteNextEntry(next_seven_sixaxis_state);
    system.ApplicationMemory().WriteBlock(transfer_memory, &seven_sixaxis_lifo,
                                          sizeof(seven_sixaxis_lifo));
}

void SevenSixAxis::SetTransferMemoryAddress(Common::ProcessAddress t_mem, uint64_t aruid) {
    std::scoped_lock lock{transfer_memory_mutex};
    transfer_memory = t_mem;
    transfer_memory_aruid = aruid;
}

void SevenSixAxis::ClearTransferMemory(uint64_t aruid) {
    std::scoped_lock lock{transfer_memory_mutex};
    if (transfer_memory_aruid == aruid) {
        transfer_memory = 0;
        transfer_memory_aruid = 0;
    }
}

void SevenSixAxis::ResetTimestamp() {
    last_saved_timestamp = last_global_timestamp;
}

} // namespace Service::HID
