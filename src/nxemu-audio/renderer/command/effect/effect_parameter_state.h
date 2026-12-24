// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

enum class EffectParameterState : uint8_t
{
    Initialized,
    Updating,
    Updated,
};
