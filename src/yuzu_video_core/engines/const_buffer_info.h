// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace Tegra::Engines {

struct ConstBufferInfo {
    GPUVAddr address;
    uint32_t size;
    bool enabled;
};

} // namespace Tegra::Engines
