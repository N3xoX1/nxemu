// SPDX-License-Identifier: GPL-2.0-or-later
// The motion samples of the console go to memory that the game lends. Once the game has taken it back,
// nothing may be written there. The real class runs on a small stand-in for the system (shims).

#include <cstdio>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/memory.h"
#include "hid_core/resources/six_axis/seven_six_axis.h"

int main() {
    int failures{};
    const auto check{[&](bool ok, const char* label) {
        if (!ok) {
            ++failures;
            std::printf("FAIL: %s\n", label);
        }
    }};
    Core::System system;
    Core::Timing::CoreTiming timing;
    Service::HID::SevenSixAxis axis{system};
    (void)axis.Activate();
    const auto writes{[&] {
        system.memory.writes = 0;
        axis.OnUpdate(timing);
        return system.memory.writes;
    }};
    constexpr uint64_t APPLET{0x51}, OTHER_APPLET{0x52};

    check(writes() == 0, "no memory lent, nothing written");
    axis.SetTransferMemoryAddress(0x1000, APPLET);
    check(writes() == 1 && system.memory.last_address == 0x1000, "samples go to the memory that is lent");
    axis.ClearTransferMemory(OTHER_APPLET);
    check(writes() == 1, "another applet does not stop the samples");
    axis.ClearTransferMemory(APPLET);
    check(writes() == 0, "nothing is written once the memory is taken back");
    axis.SetTransferMemoryAddress(0x2000, OTHER_APPLET);
    check(writes() == 1 && system.memory.last_address == 0x2000, "samples start again with new memory");
    if (failures == 0) {
        std::printf("seven six axis: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
