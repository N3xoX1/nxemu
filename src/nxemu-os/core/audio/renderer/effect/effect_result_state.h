// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include <cstdint>

namespace AudioCore::Renderer {

struct EffectResultState {
    std::array<uint8_t, 0x80> state;
};

} // namespace AudioCore::Renderer
