// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace Shader::Ampere {
struct Instruction {
    std::array<uint32_t, 4> words;

    uint32_t Bits(uint32_t offset, uint32_t count) const {
        uint64_t bits = words[offset / 32];
        if (offset / 32 + 1 < words.size())
            bits |= uint64_t{words[offset / 32 + 1]} << 32;
        return static_cast<uint32_t>((bits >> (offset % 32)) & ((uint64_t{1} << count) - 1));
    }
};
static_assert(sizeof(Instruction) == 16);
} // namespace Shader::Ampere
