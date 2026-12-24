/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <cstdint>

namespace Dynarmic::A64
{

/// The encodings of a disabled feature are undefined.
enum class ArchFeature : std::uint32_t
{
    LSE = 0x00000001,
    LRCPC = 0x00000002,
    /// FEAT_PAuth with the instruction and data keys disabled (SCTLR_EL1.EnIA/EnIB/EnDA/EnDB = 0)
    PAuth = 0x00000004,
    /// FEAT_LSE2: an atomic access may be unaligned when it stays within a 16-byte block
    LSE2 = 0x00000008,
};

constexpr ArchFeature no_arch_features = static_cast<ArchFeature>(0);
constexpr ArchFeature all_arch_features = static_cast<ArchFeature>(0x0000000F);

constexpr ArchFeature operator|(ArchFeature f1, ArchFeature f2)
{
    return static_cast<ArchFeature>(static_cast<std::uint32_t>(f1) | static_cast<std::uint32_t>(f2));
}

constexpr ArchFeature operator&(ArchFeature f1, ArchFeature f2)
{
    return static_cast<ArchFeature>(static_cast<std::uint32_t>(f1) & static_cast<std::uint32_t>(f2));
}

} // namespace Dynarmic::A64
