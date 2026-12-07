// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <limits>
#include <optional>

#include "yuzu_common/common_types.h"

namespace Core::Memory {

// Limit concurrent instruction exchanges to NOP and PC-relative branches from the
// AArch64 exchangeable set. A caller must also check that the target stays in guest text.
inline std::optional<VAddr> NceCheatBranchTarget(VAddr pc, u32 instruction) {
    if (instruction == 0xd503201f) { // NOP
        return pc;
    }

    u32 immediate;
    unsigned bits;
    if ((instruction & 0x7c000000) == 0x14000000) { // B / BL
        immediate = instruction & 0x03ffffff;
        bits = 26;
    } else if ((instruction & 0xff000010) == 0x54000000 || // B.cond
               (instruction & 0x7e000000) == 0x34000000) { // CBZ / CBNZ
        immediate = (instruction >> 5) & 0x7ffff;
        bits = 19;
    } else if ((instruction & 0x7e000000) == 0x36000000) { // TBZ / TBNZ
        immediate = (instruction >> 5) & 0x3fff;
        bits = 14;
    } else {
        return std::nullopt;
    }

    const u32 sign = 1u << (bits - 1);
    const s64 offset = (static_cast<s64>(immediate ^ sign) - sign) * 4;
    if (offset >= 0) {
        const u64 distance = static_cast<u64>(offset);
        if (distance <= std::numeric_limits<VAddr>::max() - pc) {
            return pc + distance;
        }
    } else if (const u64 distance = static_cast<u64>(-offset); distance <= pc) {
        return pc - distance;
    }
    return std::nullopt;
}

} // namespace Core::Memory
