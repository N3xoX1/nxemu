// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/decode.h"

namespace VideoCommon {

/// True when a program has an instruction writing guest memory: a buffer or an image.
/// Reads the code only, so it is known before the program is compiled.
/// @param code Program without its header
/// @param address Address of the first word, relative to the program region
[[nodiscard]] inline bool WritesGuestMemory(std::span<const uint64_t> code, uint32_t address) {
    for (const uint64_t instruction : code) {
        const bool is_schedule{address % 32 == 0};
        address += sizeof(uint64_t);
        if (is_schedule) {
            continue;
        }
        try {
            switch (Shader::Maxwell::Decode(instruction)) {
            case Shader::Maxwell::Opcode::ATOM:
            case Shader::Maxwell::Opcode::ATOM_cas:
            case Shader::Maxwell::Opcode::RED:
            case Shader::Maxwell::Opcode::ST:
            case Shader::Maxwell::Opcode::STG:
            case Shader::Maxwell::Opcode::SUATOM:
            case Shader::Maxwell::Opcode::SUATOM_cas:
            case Shader::Maxwell::Opcode::SURED:
            case Shader::Maxwell::Opcode::SUST:
                return true;
            default:
                break;
            }
        } catch (const Shader::NotImplementedException&) {
            // Data between the instructions
        }
    }
    return false;
}

} // namespace VideoCommon
