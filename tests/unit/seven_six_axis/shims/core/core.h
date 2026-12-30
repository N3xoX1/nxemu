// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "core/memory.h"
#include "hid_core/hid_core.h"

namespace Core {
class System {
public:
    Memory::Memory memory;
    HID::HIDCore hid;
    Memory::Memory& ApplicationMemory() {
        return memory;
    }
    HID::HIDCore& HIDCore() {
        return hid;
    }
};
} // namespace Core
