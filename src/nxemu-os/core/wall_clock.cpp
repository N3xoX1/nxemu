// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/steady_clock.h"
#include <cstdint>
#include "core/wall_clock.h"

#if defined(_M_X64) || defined(ARCHITECTURE_x86_64)
#include "common/x64/cpu_detect.h"
#include "core/x64/native_clock.h"
#include "common/x64/rdtsc.h"
#endif

#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
#include "core/arm64/native_clock.h"
#endif

namespace Common {

class StandardWallClock final : public WallClock {
public:
    explicit StandardWallClock() {}

    std::chrono::nanoseconds GetTimeNS() const override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
    }

    std::chrono::microseconds GetTimeUS() const override {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
    }

    std::chrono::milliseconds GetTimeMS() const override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
    }

    int64_t GetCNTPCT() const override {
        return GetUptime() * NsToCNTPCTRatio::num / NsToCNTPCTRatio::den;
    }

    int64_t GetGPUTick() const override {
        return GetUptime() * NsToGPUTickRatio::num / NsToGPUTickRatio::den;
    }

    int64_t GetUptime() const override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    bool IsNative() const override {
        return false;
    }
};

std::unique_ptr<WallClock> CreateOptimalClock([[maybe_unused]] uint32_t host_counter_frequency) {
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64)
    const auto& caps = GetCPUCaps();

    if (caps.invariant_tsc && caps.tsc_frequency >= std::nano::den) {
        return std::make_unique<X64::NativeClock>(caps.tsc_frequency);
    } else {
        // Fallback to StandardWallClock if the hardware TSC
        // - Is not invariant
        // - Is not more precise than 1 GHz (1ns resolution)
        return std::make_unique<StandardWallClock>();
    }
#elif defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    if (host_counter_frequency == 0) {
        return std::make_unique<StandardWallClock>();
    }
    return std::make_unique<Arm64::NativeClock>(host_counter_frequency);
#else
    return std::make_unique<StandardWallClock>();
#endif
}

std::unique_ptr<WallClock> CreateStandardWallClock() {
    return std::make_unique<StandardWallClock>();
}

} // namespace Common
