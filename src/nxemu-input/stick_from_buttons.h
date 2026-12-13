// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "device_interface.h"

class StickFromButton final : public DeviceFactory<InputDevice>
{
public:
    std::unique_ptr<InputDevice> Create(const Common::ParamPackage & params) override;
};
