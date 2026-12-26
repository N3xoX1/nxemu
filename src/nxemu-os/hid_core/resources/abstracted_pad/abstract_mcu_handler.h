// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include "core/hle/result.h"
#include "hid_core/hid_types.h"

namespace Service::HID {
struct IAbstractedPad;
class NpadAbstractedPadHolder;
class NpadAbstractPropertiesHandler;

enum class NpadMcuState : uint32_t {
    None,
    Available,
    Active,
};

struct NpadMcuHolder {
    NpadMcuState state;
    INSERT_PADDING_BYTES(0x4);
    IAbstractedPad* abstracted_pad;
};
static_assert(sizeof(NpadMcuHolder) == 0x10, "NpadMcuHolder is an invalid size");

/// Handles Npad request from HID interfaces
class NpadAbstractMcuHandler final {
public:
    explicit NpadAbstractMcuHandler();
    ~NpadAbstractMcuHandler();

    void SetAbstractPadHolder(NpadAbstractedPadHolder* holder);
    void SetPropertiesHandler(NpadAbstractPropertiesHandler* handler);

    Result IncrementRefCounter();
    Result DecrementRefCounter();

    void UpdateMcuState();
    Result GetAbstractedPad(IAbstractedPad** data, uint32_t mcu_index);
    NpadMcuState GetMcuState(uint32_t mcu_index);
    Result SetMcuState(bool is_enabled, uint32_t mcu_index);

private:
    NpadAbstractedPadHolder* abstract_pad_holder{nullptr};
    NpadAbstractPropertiesHandler* properties_handler{nullptr};

    int32_t ref_counter{};
    std::array<NpadMcuHolder, 2> mcu_holder{};
};
} // namespace Service::HID
