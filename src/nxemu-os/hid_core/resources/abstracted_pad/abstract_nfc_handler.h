// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include "core/hle/result.h"
#include "hid_core/hid_types.h"

namespace Kernel {
class KReadableEvent;
}

enum class NpadNfcState : uint32_t {
    Unavailable,
    Available,
    Active,
};

namespace Service::HID {
class NpadAbstractedPadHolder;
class NpadAbstractPropertiesHandler;

/// Handles Npad request from HID interfaces
class NpadAbstractNfcHandler final {
public:
    explicit NpadAbstractNfcHandler();
    ~NpadAbstractNfcHandler();

    void SetAbstractPadHolder(NpadAbstractedPadHolder* holder);
    void SetPropertiesHandler(NpadAbstractPropertiesHandler* handler);

    Result IncrementRefCounter();
    Result DecrementRefCounter();

    void UpdateNfcState();
    bool HasNfcSensor();
    bool IsNfcActivated();

    Result GetAcquireNfcActivateEventHandle(Kernel::KReadableEvent** out_event);
    void SetInputEvent(Kernel::KEvent* event);

    Result ActivateNfc(bool is_enabled);

    Result GetXcdHandleWithNfc(uint64_t& out_xcd_handle) const;

private:
    NpadAbstractedPadHolder* abstract_pad_holder{nullptr};
    NpadAbstractPropertiesHandler* properties_handler{nullptr};

    int32_t ref_counter{};
    Kernel::KEvent* nfc_activate_event{nullptr};
    Kernel::KEvent* input_event{nullptr};
    uint64_t xcd_handle{};
    NpadNfcState sensor_state{NpadNfcState::Unavailable};
};
} // namespace Service::HID
