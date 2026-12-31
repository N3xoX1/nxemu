// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/logging/log.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"

namespace Service::AM {

class IGraphicsScaleController final : public ServiceFramework<IGraphicsScaleController> {
public:
    explicit IGraphicsScaleController(Core::System& system_)
        : ServiceFramework{system_, "IGraphicsScaleController"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {10, D<&IGraphicsScaleController::GetCurrentGraphicsScale>, "GetCurrentGraphicsScale"},
            {1050, D<&IGraphicsScaleController::SetGraphicsScaleChangedNotificationEnabled>, "SetGraphicsScaleChangedNotificationEnabled"},
        };
        // clang-format on
        RegisterHandlers(functions);
    }

private:
    // nn::oe::GetCurrentGraphicsScale accepts only 10, 20 or 30.
    static constexpr uint32_t GRAPHICS_SCALE_DEFAULT = 10;

    Result GetCurrentGraphicsScale(Out<uint32_t> out_scale, Out<uint32_t> out_unknown1, Out<uint32_t> out_unknown2) {
        *out_scale = GRAPHICS_SCALE_DEFAULT;
        *out_unknown1 = 0;
        *out_unknown2 = 0;
        R_SUCCEED();
    }

    Result SetGraphicsScaleChangedNotificationEnabled(bool enabled) {
        LOG_DEBUG(Service_AM, "called, enabled={}", enabled);
        R_SUCCEED();
    }
};

} // namespace Service::AM
