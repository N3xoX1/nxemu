// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/psc/time/common.h"
#include "core/hle/service/psc/time/manager.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"

namespace SaveState {
class Archive;
}

namespace Core {
class System;
}

namespace Service::PSC::Time {

class SteadyClock final : public ServiceFramework<SteadyClock> {
public:
    explicit SteadyClock(Core::System& system, std::shared_ptr<TimeManager> manager,
                         bool can_write_steady_clock, bool can_write_uninitialized_clock);

    ~SteadyClock() override = default;

    Result GetCurrentTimePoint(Out<SteadyClockTimePoint> out_time_point);
    Result GetTestOffset(Out<int64_t> out_test_offset);
    Result SetTestOffset(int64_t test_offset);
    Result GetRtcValue(Out<int64_t> out_rtc_value);
    Result IsRtcResetDetected(Out<bool> out_is_detected);
    Result GetSetupResultValue(Out<Result> out_result);
    Result GetInternalOffset(Out<int64_t> out_internal_offset);

    // It has nothing that changes after it is made.
    void Serialize(SaveState::Archive&) {}

private:
    Core::System& m_system;

    StandardSteadyClockCore& m_clock_core;
    bool m_can_write_steady_clock;
    bool m_can_write_uninitialized_clock;
};

} // namespace Service::PSC::Time
