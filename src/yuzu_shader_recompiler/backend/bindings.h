// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_types.h"

namespace Shader::Backend {

struct Bindings {
    u32 unified{};
    u32 texture_table{};
    u32 texture_scaling_index{};
    u32 image_scaling_index{};
};

} // namespace Shader::Backend
