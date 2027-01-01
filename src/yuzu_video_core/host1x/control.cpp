// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/state_archive.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/host1x/control.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/host1x/host1x.h"

namespace Tegra::Host1x {

Control::Control(Host1x& host1x_, std::stop_token stop_) : stop{stop_}, host1x(host1x_) {}

Control::~Control() = default;

void Control::ProcessMethod(Method method, uint32_t argument) {
    switch (method) {
    case Method::LoadSyncptPayload32:
        syncpoint_value = argument;
        break;
    case Method::WaitSyncpt:
    case Method::WaitSyncpt32:
        Execute(argument);
        break;
    default:
        UNIMPLEMENTED_MSG("Control method 0x{:X}", static_cast<uint32_t>(method));
        break;
    }
}

void Control::Serialize(Common::StateArchive& ar) {
    ar(syncpoint_value);
}

void Control::Execute(uint32_t data) {
    host1x.GetSyncpointManager().WaitCompleted(data, syncpoint_value, stop);
}

} // namespace Tegra::Host1x
