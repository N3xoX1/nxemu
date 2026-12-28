// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/asserts.h"
#include "core/hle/service/nvdrv/nvmemp.h"
#include "module_common/log.h"

namespace Service::Nvidia {

NVMEMP::NVMEMP(Core::System& system_) : ServiceFramework{system_, "nvmemp"} {
    static const FunctionInfo functions[] = {
        {0, &NVMEMP::Open, "Open"},
        {1, &NVMEMP::GetAruid, "GetAruid"},
    };
    RegisterHandlers(functions);
}

NVMEMP::~NVMEMP() = default;

void NVMEMP::Open(HLERequestContext& ctx) {
    UNIMPLEMENTED();
}

void NVMEMP::GetAruid(HLERequestContext& ctx) {
    UNIMPLEMENTED();
}

} // namespace Service::Nvidia
