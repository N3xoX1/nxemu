// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <limits>
#include <optional>

#include <cstdint>

namespace Core::Memory {

// The AArch64 instructions that may replace one another while other cores run them: NOP and PC-relative
// branches. Returns where the instruction goes. A caller must also check that the target stays in guest text.
// Other words are written while the application is stopped (StandardVmCallbacks::StopGuest).
inline std::optional<uint64_t> NceCheatBranchTarget(uint64_t pc, uint32_t instruction) {
    if (instruction == 0xd503201f) { // NOP
        return pc;
    }

    uint32_t immediate;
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

    const uint32_t sign = 1u << (bits - 1);
    const int64_t offset = (static_cast<int64_t>(immediate ^ sign) - sign) * 4;
    if (offset >= 0) {
        const uint64_t distance = static_cast<uint64_t>(offset);
        if (distance <= std::numeric_limits<uint64_t>::max() - pc) {
            return pc + distance;
        }
    } else if (const uint64_t distance = static_cast<uint64_t>(-offset); distance <= pc) {
        return pc - distance;
    }
    return std::nullopt;
}

// Whether the host can run this word in place of a guest instruction. The native code patcher rewrote the
// exceptions, system registers and exclusives of the text at load (nxemu-cpu nce/patcher.cpp), so a cheat must not
// bring new ones; hints, barriers and the NZCV, FPCR and FPSR registers run as they are. Same rule as for the code
// caves of patch sets (nxemu-loader core/file_sys/patch_sets.cpp NativeCodeProblem).
inline bool NceCheatWordRunsNatively(uint32_t w) {
    if ((w & 0xFF000000) == 0xD4000000) { // svc, hvc, smc, brk, hlt, dcps
        return false;
    }
    if ((w & 0xFFC00000) == 0xD5000000) { // system instructions
        const uint32_t reg = (w >> 5) & 0xFFFF;
        const bool move = (w & 0xFFD00000) == 0xD5100000; // mrs, msr (register)
        return (w & 0xFFFFF01F) == 0xD503201F || (w & 0xFFFFF01F) == 0xD503301F ||
               (move && (reg == 0xDA10 || reg == 0xDA20 || reg == 0xDA21));
    }
    return (w & 0x3F800000) != 0x08000000; // exclusive loads and stores
}

} // namespace Core::Memory
