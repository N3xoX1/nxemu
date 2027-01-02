// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include "yuzu_common/common_funcs.h"

namespace Core {
class System;
}
namespace Core::HID {
struct HIDCore;
}
namespace Core::Timing {
class CoreTiming;
}

namespace Service::HID {
class ControllerBase {
public:
    explicit ControllerBase(Core::HID::HIDCore& hid_core_) : hid_core{hid_core_} {}
    virtual ~ControllerBase() = default;
    virtual void OnInit() = 0;
    virtual void OnRelease() = 0;
    virtual void OnUpdate(const Core::Timing::CoreTiming& core_timing) = 0;
    bool Activate() {
        is_activated = true;
        return true;
    }
    bool IsControllerActivated() const {
        return is_activated;
    }

protected:
    bool is_activated{};
    Core::HID::HIDCore& hid_core;
};
} // namespace Service::HID
