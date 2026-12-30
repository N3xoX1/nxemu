// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "nxemu-module-spec/input.h"

namespace Core::HID {
struct ConsoleInput {
    void GetConsoleState(InputConsoleState&) const {}
};
struct HIDCore {
    ConsoleInput input;
    const ConsoleInput& Input() const {
        return input;
    }
};
} // namespace Core::HID
