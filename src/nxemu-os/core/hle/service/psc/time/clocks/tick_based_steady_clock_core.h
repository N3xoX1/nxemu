// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>

#include "common/uuid.h"
#include <cstdint>
#include "core/hle/service/psc/time/clocks/steady_clock_core.h"

namespace Core {
class System;
}

namespace Service::PSC::Time {
class TickBasedSteadyClockCore : public SteadyClockCore {
public:
    explicit TickBasedSteadyClockCore(Core::System& system) : m_system{system} {}
    ~TickBasedSteadyClockCore() override = default;

    Result GetCurrentTimePointImpl(SteadyClockTimePoint& out_time_point) override;
    int64_t GetCurrentRawTimePointImpl() override;
    int64_t GetTestOffsetImpl() const override;
    void SetTestOffsetImpl(int64_t offset) override;
    int64_t GetInternalOffsetImpl() const override;
    void SetInternalOffsetImpl(int64_t offset) override;

    Result GetRtcValueImpl(int64_t& out_value) override {
        R_RETURN(ResultNotImplemented);
    }

    Result GetSetupResultValueImpl() override {
        R_SUCCEED();
    }

private:
    Core::System& m_system;

    ClockSourceId m_clock_source_id{Common::UUID::MakeRandom()};
};
} // namespace Service::PSC::Time
