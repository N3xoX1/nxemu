// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "yuzu_shader_recompiler/program_header.h"
#include <algorithm>
#include <array>
#include <cstring>
namespace VideoCommon
{
/// A mask over the dynamic vertex attribute types of a pipeline key (two bits per attribute) with
/// both bits set for each generic input the vertex program header declares
[[nodiscard]] inline uint64_t DeclaredInputTypeMask(const Shader::ProgramHeader& sph) noexcept {
    uint64_t mask{};
    for (uint32_t attribute = 0; attribute < 32; ++attribute) {
        if (std::ranges::any_of(sph.vtg.InputGeneric(attribute), [](bool used) { return used; })) {
            mask |= uint64_t{3} << (attribute * 2);
        }
    }
    // A header that declares no generic input does not tell which attributes the draw needs:
    // masking them all turns the whole scene of Pokemon Legends Z-A into one flat color.
    // Keep every attribute type in the key.
    return mask != 0 ? mask : ~0ULL;
}
} // namespace VideoCommon

namespace VideoCommon::ShaderProfile
{
// Canonical guest wire words, not a subset of currently observed compiler reads.
// The named NOINIT padding in ProgramHeader denotes guest header bytes, not
// host padding. Preserve reserved bits until ignoring them is proven safe.
inline std::array<uint32_t, 20> CanonicalGuestHeader(const Shader::ProgramHeader & header) noexcept
{
    static_assert(sizeof(header) == 80);
    std::array<unsigned char, 80> wire{};
    std::memcpy(wire.data(), &header, wire.size());
    std::array<uint32_t, 20> words{};
    for (size_t i = 0; i < words.size(); ++i)
        for (size_t byte = 0; byte < 4; ++byte)
            words[i] |= uint32_t(wire[i * 4 + byte]) << (8 * byte);
    return words;
}
} // namespace VideoCommon::ShaderProfile
