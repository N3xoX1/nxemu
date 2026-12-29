// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/wall_clock.h"
#include <cstdint>

namespace Common::Arm64 {

class NativeClock final : public WallClock {
public:
    explicit NativeClock(uint64_t host_cntfrq);

    std::chrono::nanoseconds GetTimeNS() const override;

    std::chrono::microseconds GetTimeUS() const override;

    std::chrono::milliseconds GetTimeMS() const override;

    int64_t GetCNTPCT() const override;

    int64_t GetGPUTick() const override;

    int64_t GetUptime() const override;

    bool IsNative() const override;

public:
    using FactorType = unsigned __int128;

private:
    FactorType ns_cntfrq_factor;
    FactorType us_cntfrq_factor;
    FactorType ms_cntfrq_factor;
    FactorType guest_cntfrq_factor;
    FactorType gputick_cntfrq_factor;
};

} // namespace Common::Arm64
