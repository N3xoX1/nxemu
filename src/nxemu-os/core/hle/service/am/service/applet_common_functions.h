// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"

namespace Kernel {
class KReadableEvent;
}

namespace Service::AM {

struct Applet;

class IAppletCommonFunctions final : public ServiceFramework<IAppletCommonFunctions> {
public:
    explicit IAppletCommonFunctions(Core::System& system_, std::shared_ptr<Applet> applet_);
    ~IAppletCommonFunctions() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result SetHomeButtonDoubleClickEnabled(bool home_button_double_click_enabled);
    Result GetHomeButtonDoubleClickEnabled(Out<bool> out_home_button_double_click_enabled);
    Result SetDisplayMagnification(float x, float y, float width, float height);
    Result SetCpuBoostRequestPriority(int32_t priority);
    Result SetApplicationCoreUsageMode(uint32_t mode);
    Result GetCurrentApplicationId(Out<uint64_t> out_application_id);
    Result SetGpuTimeSliceBoost(int64_t time_span);
    Result GetGpuErrorEventForApplet(OutCopyHandle<Kernel::KReadableEvent> out_event);
    Result Unknown350(Out<uint16_t> out_unknown);

    const std::shared_ptr<Applet> applet;
};

} // namespace Service::AM
