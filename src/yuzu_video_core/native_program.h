// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ampere/instruction.h"
#include "yuzu_shader_recompiler/stage.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCommon {

/// Bytes of the shader header in front of the code of a Switch 2 graphics program.
constexpr uint32_t NATIVE_HEADER_SIZE = 128;

/// A Switch 2 program converted to Maxwell code
struct NativeProgram {
    /// Shader header, instructions with Maxwell scheduling words, then the map of original addresses
    std::shared_ptr<const std::vector<uint64_t>> code;
    uint64_t hash{};
    /// Identifies the original instructions, whatever they were converted to
    uint64_t key{};
    /// Bytes of guest memory the program came from, header included
    size_t source_size{};
    /// Constant buffer that holds the texture handles, when the program names one
    std::optional<uint32_t> texture_bound;
    /// Instructions that decide whether a trap is reachable, checked on each dispatch
    std::vector<Shader::Ampere::Instruction> trap_prefix;
    /// The code holds the original Ampere instructions after the header, which the shader
    /// recompiler translates itself, instead of Maxwell code converted from them
    bool ampere_code{};


    [[nodiscard]] size_t CodeBytes() const noexcept {
        return code->size() * sizeof(uint64_t);
    }
};

/// Reads the instructions of the program at address. Throws Shader::Exception when there is none.
[[nodiscard]] std::vector<Shader::Ampere::Instruction> ReadNativeCode(Tegra::MemoryManager& gpu_memory,
                                                                      GPUVAddr address);

using ReadConstant = std::function<std::optional<uint32_t>(uint32_t bank, uint32_t offset)>;

/// Reads the program at address and converts it. Throws Shader::Exception when that is not possible.
[[nodiscard]] std::shared_ptr<const NativeProgram> LoadNativeProgram(Tegra::MemoryManager& gpu_memory,
                                                                      GPUVAddr address, Shader::Stage stage,
                                                                      const ReadConstant& read_constant);

/// Throws when a trap of the program could be reached with the current constants.
void CheckTrapGuards(const NativeProgram& program, const ReadConstant& read_constant);

} // namespace VideoCommon
