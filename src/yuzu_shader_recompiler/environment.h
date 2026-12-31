// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>

#include <cstdint>
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_shader_recompiler/stage.h"

namespace Shader {

enum class TextureQueryKind { Type, Format, Integer, Samples, Numeric };

/// Sizes of the bound texture (TIC) and sampler (TSC) tables.
struct TexturePoolInfo {
    uint32_t num_textures{};
    uint32_t num_samplers{};
    /// The sampler is selected by the texture index instead of the handle's sampler field.
    bool linked_samplers{};
};

/// How far, in bytes, a guest program may reach from its start. The shader cache looks this far
/// for a program's end, and control flow analysis refuses a program that goes farther.
inline constexpr uint32_t MAX_PROGRAM_SIZE{0x100000};

/// Builds a texture handle from its constant buffer words: read_cbuf(index, offset) returns one.
template <typename Read>
[[nodiscard]] uint32_t ResolveTextureHandle(const TextureHandleSource& source, Read&& read_cbuf) {
    uint32_t handle = ((read_cbuf(source.cbuf_index, source.cbuf_offset) << source.shift_left) &
                  source.mask) |
                 source.handle_or_bits;
    if (source.has_secondary) {
        handle |= (read_cbuf(source.secondary_cbuf_index, source.secondary_cbuf_offset)
                   << source.secondary_shift_left) &
                  source.secondary_mask;
    }
    for (const TextureHandleTerm& term : source.extra_terms) {
        handle |= (read_cbuf(term.cbuf_index, term.cbuf_offset) << term.shift_left) & term.mask;
    }
    return handle;
}

class Environment {
public:
    virtual ~Environment() = default;

    [[nodiscard]] virtual uint64_t ReadInstruction(uint32_t address) = 0;

    /// Where the instruction at a guest address is. The code of converted programs has other addresses.
    [[nodiscard]] virtual uint32_t TranslateProgramAddress(uint32_t address) const { return address; }

    /// The program was converted from Switch 2 code and can use instructions Maxwell does not have.
    /// Returns true when the constant buffer holds a pointer to mapped memory at this offset
    [[nodiscard]] virtual bool IsCbufStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset) {
        return true;
    }

    /// Returns true when the memory that constant buffer pointer points to holds a pointer to
    /// mapped memory at the indirect offset
    [[nodiscard]] virtual bool IsCbufIndirectStorageBufferPointer(uint32_t cbuf_index, uint32_t cbuf_offset,
                                                                  uint32_t indirect_offset) {
        return true;
    }

    [[nodiscard]] virtual bool IsNativeProgram() const { return false; }

    /// True when the code is the Switch 2 program's own Ampere instructions, 16 bytes each from
    /// AMPERE_CODE_START, rather than Maxwell code converted from them
    [[nodiscard]] virtual bool IsAmpereCode() const { return false; }


    /// Bytes of local memory at the end of the 24 bit local address space.
    [[nodiscard]] virtual uint32_t LocalMemoryHighSize() const { return 0; }

    [[nodiscard]] virtual uint32_t ReadCbufValue(uint32_t cbuf_index, uint32_t cbuf_offset) = 0;

    // Preserve the source of a handle used only to classify a texture. Literal
    // constant folding and branch-table reads still use ReadCbufValue directly.
    [[nodiscard]] uint32_t ResolveTextureHandle(const TextureHandleSource& source) {
        return Shader::ResolveTextureHandle(
            source, [this](uint32_t index, uint32_t offset) { return ReadCbufValue(index, offset); });
    }
    [[nodiscard]] virtual uint32_t ReadTextureQuery(const TextureHandleSource& source, TextureQueryKind kind) {
        return QueryTextureHandle(ResolveTextureHandle(source), kind);
    }
    [[nodiscard]] uint32_t QueryTextureHandle(uint32_t handle, TextureQueryKind kind) {
        switch (kind) {
        case TextureQueryKind::Type: return static_cast<uint32_t>(ReadTextureType(handle));
        case TextureQueryKind::Format: return static_cast<uint32_t>(ReadTexturePixelFormat(handle));
        case TextureQueryKind::Integer: return IsTexturePixelFormatInteger(handle);
        case TextureQueryKind::Samples: return ReadTextureSamples(handle);
        case TextureQueryKind::Numeric: return static_cast<uint32_t>(ReadTextureNumericType(handle));
        }
        return 0;
    }

    // Zero means this environment cannot provide the bound size (e.g. an old cache).
    [[nodiscard]] virtual uint32_t ReadCbufSize([[maybe_unused]] uint32_t cbuf_index) { return 0; }

    // Number of entries in the compute TIC table. Zero means unavailable.
    [[nodiscard]] virtual uint32_t ReadTextureTableSize() { return 0; }

    // Tables indexed by texture handles that are only known when the shader runs.
    // Empty means this environment cannot provide them.
    [[nodiscard]] virtual std::optional<TexturePoolInfo> ReadTexturePoolInfo() {
        return std::nullopt;
    }

    [[nodiscard]] virtual TextureType ReadTextureType(uint32_t raw_handle) = 0;

    [[nodiscard]] virtual TexturePixelFormat ReadTexturePixelFormat(uint32_t raw_handle) = 0;

    [[nodiscard]] virtual bool IsTexturePixelFormatInteger(uint32_t raw_handle) = 0;

    // Samples per texel of the bound texture. Asked only for a texture the shader queries
    // without accessing it otherwise. One when the environment cannot tell (old caches).
    [[nodiscard]] virtual uint32_t ReadTextureSamples([[maybe_unused]] uint32_t raw_handle) { return 1; }

    // Asked only for a texture whose texels the shader reads as raw bits. Float when the
    // environment cannot tell (old caches).
    [[nodiscard]] virtual TextureNumericType ReadTextureNumericType([[maybe_unused]] uint32_t raw_handle) {
        return TextureNumericType::Float;
    }

    [[nodiscard]] virtual uint32_t ReadViewportTransformState() = 0;

    [[nodiscard]] virtual uint32_t TextureBoundBuffer() const = 0;

    [[nodiscard]] virtual uint32_t LocalMemorySize() const = 0;

    [[nodiscard]] virtual uint32_t SharedMemorySize() const = 0;

    [[nodiscard]] virtual std::array<uint32_t, 3> WorkgroupSize() const = 0;

    [[nodiscard]] virtual bool HasHLEMacroState() const = 0;

    [[nodiscard]] virtual std::optional<ReplaceConstant> GetReplaceConstBuffer(uint32_t bank,
                                                                               uint32_t offset) = 0;

    virtual void Dump(uint64_t pipeline_hash, uint64_t shader_hash) = 0;

    [[nodiscard]] const ProgramHeader& SPH() const noexcept {
        return sph;
    }

    [[nodiscard]] const std::array<uint32_t, 8>& GpPassthroughMask() const noexcept {
        return gp_passthrough_mask;
    }

    /// Task and mesh programs: SET_MESH_SHADER_A, SET_MESH_SHADER_B and SET_MESH_INIT_SHADER
    [[nodiscard]] const std::array<uint32_t, 3>& MeshRegisters() const noexcept {
        return mesh_registers;
    }

    /// Mesh programs: the header of the pass-through geometry program bound with them, whose
    /// output map names the per-primitive outputs
    [[nodiscard]] const ProgramHeader& MeshPrimitiveHeader() const noexcept {
        return mesh_primitive_header;
    }

    [[nodiscard]] Stage ShaderStage() const noexcept {
        return stage;
    }

    [[nodiscard]] uint32_t StartAddress() const noexcept {
        return start_address;
    }

    [[nodiscard]] bool IsProprietaryDriver() const noexcept {
        return is_proprietary_driver;
    }

protected:
    ProgramHeader sph{};
    std::array<uint32_t, 8> gp_passthrough_mask{};
    std::array<uint32_t, 3> mesh_registers{};
    ProgramHeader mesh_primitive_header{};
    Stage stage{};
    uint32_t start_address{};
    bool is_proprietary_driver{};
};

} // namespace Shader
