// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/wall_clock.h"
#include <cstdint>

namespace Common::X64 {

class NativeClock final : public WallClock {
public:
    explicit NativeClock(uint64_t rdtsc_frequency_);

    std::chrono::nanoseconds GetTimeNS() const override;

    std::chrono::microseconds GetTimeUS() const override;

    std::chrono::milliseconds GetTimeMS() const override;

    int64_t GetCNTPCT() const override;

    int64_t GetGPUTick() const override;

    int64_t GetUptime() const override;

    bool IsNative() const override;

private:
    uint64_t rdtsc_frequency;

    uint64_t ns_rdtsc_factor;
    uint64_t us_rdtsc_factor;
    uint64_t ms_rdtsc_factor;
    uint64_t cntpct_rdtsc_factor;
    uint64_t gputick_rdtsc_factor;
};

} // namespace Common::X64
