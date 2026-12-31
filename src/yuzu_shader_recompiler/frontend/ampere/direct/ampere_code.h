// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ampere/instruction.h"
#include "yuzu_shader_recompiler/frontend/maxwell/location.h"

// Layout of a Switch 2 program the shader recompiler translates from its own Ampere instructions.
//
// The environment's code is the 0x50-byte program header (zero for compute programs), then the
// 16-byte instructions, so instruction i is at byte AMPERE_CODE_START + 16 * i. The control flow
// graph and the structurizer keep their Maxwell Location type: instruction i is the i-th
// instruction slot of a Maxwell program starting at AMPERE_CODE_START (Maxwell has a scheduling
// word before every three instructions, which Location steps over), so ordering, splitting and
// "next instruction" work unchanged.

namespace Shader::Ampere {

constexpr uint32_t AMPERE_CODE_START = 0x50;

/// Maxwell instruction slot of a location: offsets 8, 16, 24 are slots 0, 1, 2; 40, 48, 56 are 3...
constexpr uint32_t MaxwellSlot(uint32_t offset) {
    return (offset / 32) * 3 + (offset % 32) / 8 - 1;
}

constexpr uint32_t FIRST_SLOT = MaxwellSlot(Maxwell::Location{AMPERE_CODE_START}.Offset());

/// Index of the Ampere instruction a location names
constexpr uint32_t InstructionIndex(Maxwell::Location location) {
    return MaxwellSlot(location.Offset()) - FIRST_SLOT;
}

constexpr uint32_t InstructionIndex(uint32_t location_offset) {
    return MaxwellSlot(location_offset) - FIRST_SLOT;
}

/// Location of Ampere instruction index
constexpr Maxwell::Location LocationOf(uint32_t index) {
    const uint32_t slot = index + FIRST_SLOT;
    return Maxwell::Location{(slot / 3) * 32 + (slot % 3) * 8 + 8};
}

/// Byte offset of an instruction from the start of the code (what branch targets count)
constexpr uint32_t CodeOffset(uint32_t index) {
    return index * 16;
}

static_assert(InstructionIndex(LocationOf(0)) == 0);
static_assert(InstructionIndex(LocationOf(1)) == 1);
static_assert(InstructionIndex(LocationOf(2)) == 2);
static_assert(InstructionIndex(LocationOf(3)) == 3);
static_assert(InstructionIndex(LocationOf(1000)) == 1000);
static_assert(LocationOf(0) + 1 == LocationOf(1));
static_assert(LocationOf(2) + 1 == LocationOf(3));
static_assert(LocationOf(0) == Maxwell::Location{AMPERE_CODE_START});

inline Instruction ReadAmpereInstruction(Environment& env, uint32_t index) {
    const uint32_t address = AMPERE_CODE_START + index * 16;
    const uint64_t low = env.ReadInstruction(address);
    const uint64_t high = env.ReadInstruction(address + 8);
    return Instruction{{static_cast<uint32_t>(low), static_cast<uint32_t>(low >> 32),
                        static_cast<uint32_t>(high), static_cast<uint32_t>(high >> 32)}};
}

} // namespace Shader::Ampere
