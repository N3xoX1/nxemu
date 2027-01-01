// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <mutex>
#include "common/quaternion.h"
#include "yuzu_common/typed_address.h"
#include "hid_core/resources/controller_base.h"
#include "hid_core/resources/ring_lifo.h"

namespace Core {
class System;
} // namespace Core

namespace SaveState {
class Archive;
}

namespace Service::HID {
class SevenSixAxis final : public ControllerBase {
public:
    explicit SevenSixAxis(Core::System& system_);
    ~SevenSixAxis() override;

    // Called when the controller is initialized
    void OnInit() override;

    // When the controller is released
    void OnRelease() override;

    // When the controller is requesting an update for the shared memory
    void OnUpdate(const Core::Timing::CoreTiming& core_timing) override;

    // Called on InitializeSevenSixAxisSensor
    void SetTransferMemoryAddress(Common::ProcessAddress t_mem, uint64_t aruid);

    // Called on FinalizeSevenSixAxisSensor, and when the applet that gave the memory goes away
    void ClearTransferMemory(uint64_t aruid);

    // Called on ResetSevenSixAxisSensorTimestamp
    void ResetTimestamp();

    void Serialize(SaveState::Archive& ar);

private:
    struct SevenSixAxisState {
        INSERT_PADDING_WORDS(2); // unused
        uint64_t timestamp{};
        uint64_t sampling_number{};
        uint64_t unknown{};
        Common::Vec3f accel{};
        Common::Vec3f gyro{};
        Common::Quaternion<float> quaternion{};
    };
    static_assert(sizeof(SevenSixAxisState) == 0x48, "SevenSixAxisState is an invalid size");

    Lifo<SevenSixAxisState, 0x21> seven_sixaxis_lifo{};
    static_assert(sizeof(seven_sixaxis_lifo) == 0xA70, "SevenSixAxisState is an invalid size");

    uint64_t last_saved_timestamp{};
    uint64_t last_global_timestamp{};

    SevenSixAxisState next_seven_sixaxis_state{};
    std::mutex transfer_memory_mutex; // OnUpdate runs on the timing thread
    Common::ProcessAddress transfer_memory{};
    uint64_t transfer_memory_aruid{};

    Core::System& system;
};
} // namespace Service::HID
