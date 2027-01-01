// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>

#include "common/bit_field.h"
#include <cstdint>
#include "core/hle/result.h"
#include "hid_core/resources/shared_memory_holder.h"

namespace Core {
class System;
} // namespace Core

namespace Kernel {
class KEvent;
class KSharedMemory;
} // namespace Kernel

namespace SaveState {
class Archive;
}

namespace Service::HID {
struct SharedMemoryFormat;
class AppletResource;
class NPadResource;

static constexpr std::size_t AruidIndexMax = 0x20;
static constexpr uint64_t SystemAruid = 0;

enum class RegistrationStatus : uint32_t {
    None,
    Initialized,
    PendingDelete,
};

struct DataStatusFlag {
    union {
        uint32_t raw{};

        BitField<0, 1, uint32_t> is_initialized;
        BitField<1, 1, uint32_t> is_assigned;
        BitField<16, 1, uint32_t> enable_pad_input;
        BitField<17, 1, uint32_t> enable_six_axis_sensor;
        BitField<18, 1, uint32_t> bit_18;
        BitField<19, 1, uint32_t> is_palma_connectable;
        BitField<20, 1, uint32_t> enable_palma_boost_mode;
        BitField<21, 1, uint32_t> enable_touchscreen;
    };
};

struct AruidRegisterList {
    std::array<RegistrationStatus, AruidIndexMax> flag{};
    std::array<uint64_t, AruidIndexMax> aruid{};
};
static_assert(sizeof(AruidRegisterList) == 0x180, "AruidRegisterList is an invalid size");

struct AruidData {
    DataStatusFlag flag{};
    uint64_t aruid{};
    SharedMemoryFormat* shared_memory_format{nullptr};
};

struct HandheldConfig {
    bool is_handheld_hid_enabled;
    bool is_force_handheld;
    bool is_joycon_rail_enabled;
    bool is_force_handheld_style_vibration;
};
static_assert(sizeof(HandheldConfig) == 0x4, "HandheldConfig is an invalid size");

struct AppletResourceHolder {
    std::shared_ptr<AppletResource> applet_resource{nullptr};
    std::recursive_mutex* shared_mutex{nullptr};
    NPadResource* shared_npad_resource{nullptr};
    std::shared_ptr<HandheldConfig> handheld_config{nullptr};
    Kernel::KEvent* input_event{nullptr};
    std::mutex* input_mutex{nullptr};
};

class AppletResource {
public:
    explicit AppletResource(Core::System& system_);
    ~AppletResource();

    Result CreateAppletResource(uint64_t aruid);

    Result RegisterAppletResourceUserId(uint64_t aruid, bool enable_input);
    void UnregisterAppletResourceUserId(uint64_t aruid);

    void FreeAppletResourceId(uint64_t aruid);

    uint64_t GetActiveAruid();
    Result GetSharedMemoryHandle(Kernel::KSharedMemory** out_handle, uint64_t aruid);
    Result GetSharedMemoryFormat(SharedMemoryFormat** out_shared_memory_format, uint64_t aruid);
    AruidData* GetAruidData(uint64_t aruid);
    AruidData* GetAruidDataByIndex(std::size_t aruid_index);

    bool IsVibrationAruidActive(uint64_t aruid) const;

    uint64_t GetIndexFromAruid(uint64_t aruid);

    Result DestroySevenSixAxisTransferMemory();

    void EnableInput(uint64_t aruid, bool is_enabled);
    bool SetAruidValidForVibration(uint64_t aruid, bool is_enabled);
    void EnableSixAxisSensor(uint64_t aruid, bool is_enabled);
    void EnablePadInput(uint64_t aruid, bool is_enabled);
    void EnableTouchScreen(uint64_t aruid, bool is_enabled);
    void SetIsPalmaConnectable(uint64_t aruid, bool is_connectable);
    void EnablePalmaBoostMode(uint64_t aruid, bool is_enabled);

    Result RegisterCoreAppletResource();
    Result UnregisterCoreAppletResource();

    void Serialize(SaveState::Archive& ar);

private:
    uint64_t active_aruid{};
    AruidRegisterList registration_list{};
    std::array<AruidData, AruidIndexMax> data{};
    std::array<SharedMemoryHolder, AruidIndexMax> shared_memory_holder{};
    int32_t ref_counter{};
    uint64_t active_vibration_aruid;

    Core::System& system;
};
} // namespace Service::HID
