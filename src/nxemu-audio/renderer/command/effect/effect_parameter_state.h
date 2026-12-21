// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_types.h"

namespace AudioCore::Renderer {

enum class EffectParameterState : u8 {
    Initialized,
    Updating,
    Updated,
};

} // namespace AudioCore::Renderer
