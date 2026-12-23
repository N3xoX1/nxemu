// SPDX-License-Identifier: GPL-2.0-or-later
// Present failure classes and the persistent acquire timeout recovery
#include "yuzu_video_core/renderer_vulkan/present_recovery.h"

#include <cstdio>
#include <string>

namespace {

using Vulkan::AcquireTimeoutRecovery;
using Vulkan::ClassifyPresentFailure;
using Vulkan::PresentFailure;
using Clock = AcquireTimeoutRecovery::Clock;
using namespace std::chrono_literals;

unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

void Classes() {
    Check(ClassifyPresentFailure(VK_ERROR_OUT_OF_HOST_MEMORY) == PresentFailure::Recreate,
          "out of host memory recreates");
    Check(ClassifyPresentFailure(VK_ERROR_OUT_OF_DEVICE_MEMORY) == PresentFailure::Recreate,
          "out of device memory recreates");
    Check(ClassifyPresentFailure(VK_ERROR_DEVICE_LOST) == PresentFailure::DeviceLost,
          "device lost is reported");
    Check(ClassifyPresentFailure(VK_ERROR_UNKNOWN) == PresentFailure::Raise, "unknown raises");
    Check(ClassifyPresentFailure(VK_ERROR_INITIALIZATION_FAILED) == PresentFailure::Raise,
          "initialization failure raises");
}

// Acquires every 50 ms (the game acquire timeout) that all time out
unsigned TimeoutsUntilRecovery(AcquireTimeoutRecovery& recovery, Clock::time_point& now,
                               std::uint64_t generation, unsigned limit = 10000) {
    for (unsigned i = 1; i <= limit; ++i) {
        now += 50ms;
        if (recovery.OnTimeout(now, generation)) {
            return i;
        }
    }
    return 0;
}

void Recovery() {
    Clock::time_point now{};
    {
        // Backpressure: a few timeouts between acquires never recover
        AcquireTimeoutRecovery recovery;
        bool recovered = false;
        for (int frame = 0; frame < 2000; ++frame) {
            for (int i = 0; i < 5; ++i) {
                now += 50ms;
                recovered |= recovery.OnTimeout(now, 1);
            }
            recovery.OnAcquired();
        }
        Check(!recovered, "short timeout streaks never recreate");
    }
    {
        // A slow presentation engine: one timeout per acquire attempt, 1 s each, three in a row
        AcquireTimeoutRecovery recovery;
        now += 1s;
        Check(!recovery.OnTimeout(now, 7), "first long timeout waits");
        now += 1s;
        Check(!recovery.OnTimeout(now, 7), "second long timeout waits");
        now += 1s;
        Check(recovery.OnTimeout(now, 7), "third long timeout in a row recreates");
    }
    {
        AcquireTimeoutRecovery recovery;
        // Persistent timeouts: recover after about a second, then back off while nothing comes
        const unsigned first = TimeoutsUntilRecovery(recovery, now, 1);
        Check(first == 21, "first recovery after one second of timeouts (" +
                               std::to_string(first) + " timeouts)");
        Check(recovery.CurrentWait() == 2s, "next wait is two seconds");
        const unsigned second = TimeoutsUntilRecovery(recovery, now, 2);
        Check(second == 41, "second recovery, on the new swapchain, after two seconds (" +
                                std::to_string(second) + ")");
        for (int i = 0; i < 10; ++i) {
            TimeoutsUntilRecovery(recovery, now, 3 + i);
        }
        Check(recovery.CurrentWait() == AcquireTimeoutRecovery::MAX_WAIT, "wait is capped");
        const unsigned capped = TimeoutsUntilRecovery(recovery, now, 100);
        Check(capped == 321, "capped recovery after sixteen seconds (" + std::to_string(capped) +
                                 ")");
        // An image resets the wait
        recovery.OnAcquired();
        Check(recovery.CurrentWait() == AcquireTimeoutRecovery::FIRST_WAIT,
              "an acquired image resets the wait");
        Check(TimeoutsUntilRecovery(recovery, now, 100) == 21, "and the next streak is short again");
    }
    {
        // A swapchain made for another reason (resize) starts a new streak
        AcquireTimeoutRecovery recovery;
        for (int i = 0; i < 15; ++i) {
            now += 50ms;
            recovery.OnTimeout(now, 1);
        }
        bool recovered = false;
        for (int i = 0; i < 15; ++i) {
            now += 50ms;
            recovered |= recovery.OnTimeout(now, 2);
        }
        Check(!recovered, "a new swapchain generation restarts the streak");
    }
}

} // namespace

int main() {
    Classes();
    Recovery();
    if (failures) {
        std::printf("present recovery: %u checks failed\n", failures);
        return 1;
    }
    std::puts("present recovery: all checks passed");
    return 0;
}
