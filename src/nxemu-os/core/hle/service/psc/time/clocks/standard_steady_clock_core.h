// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>

#include "core/hle/service/psc/time/clocks/steady_clock_core.h"

namespace Core {
class System;
}

namespace Service::PSC::Time {
class StandardSteadyClockCore : public SteadyClockCore {
public:
    explicit StandardSteadyClockCore(Core::System& system) : m_system{system} {}
    ~StandardSteadyClockCore() override = default;

    void Initialize(ClockSourceId clock_source_id, int64_t rtc_offset, int64_t internal_offset,
                    int64_t test_offset, bool is_rtc_reset_detected);

    void SetRtcOffset(int64_t offset);
    void SetContinuousAdjustment(ClockSourceId clock_source_id, int64_t time);
    void GetContinuousAdjustment(ContinuousAdjustmentTimePoint& out_time_point) const;
    void UpdateContinuousAdjustmentTime(int64_t time);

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

    std::mutex m_mutex;
    int64_t m_test_offset{};
    int64_t m_internal_offset{};
    ClockSourceId m_clock_source_id{};
    int64_t m_rtc_offset{};
    int64_t m_cached_time_point{};
    ContinuousAdjustmentTimePoint m_continuous_adjustment_time_point{};
};
} // namespace Service::PSC::Time
