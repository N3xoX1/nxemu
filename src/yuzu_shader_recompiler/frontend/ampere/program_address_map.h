// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <optional>
#include <span>
#include <vector>
#include <cstdint>

namespace Shader::Ampere {
constexpr uint64_t NativeAddressMapMagic = 0x50414d4e4544454eULL;
inline bool HasNativeAddressMap(std::span<const uint64_t> code) {
    return code.size() >= 2 && code.back() == NativeAddressMapMagic;
}
inline void AppendNativeAddressMap(std::vector<uint64_t>& code, std::span<const uint32_t> offsets) {
    if (offsets.empty()) return;
    for (uint32_t index : offsets) code.push_back(0x50U + index * 8 + ((index + 1) / 3) * 8);
    code.push_back(offsets.size());
    code.push_back(NativeAddressMapMagic);
}
inline std::optional<uint32_t> NativeProgramAddress(std::span<const uint64_t> code, uint32_t address) {
    if (!HasNativeAddressMap(code) || address % 16) return {};
    const uint64_t count = code[code.size() - 2];
    if (!count || count > 65536 || count + 2 > code.size() || address / 16 >= count) return {};
    const size_t start = code.size() - static_cast<size_t>(count) - 2;
    const uint64_t target = code[start + address / 16];
    if (target < 0x50 || target >= start * 8 || target % 8 || target % 32 == 0) return {};
    return static_cast<uint32_t>(target);
}
} // namespace Shader::Ampere
