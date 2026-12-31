// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <vector>
#include "yuzu_shader_recompiler/frontend/ampere/instruction.h"

namespace Shader::Ampere {
// A general-purpose register operand: the first bit of its 8-bit field and how many consecutive
// registers it names. The field at bit 16 is the destination, as is a texture operation's at 64.
struct RegisterOperand {
    uint32_t bit, count;
};
struct RegisterOperands {
    std::array<RegisterOperand, 4> operands{};
    uint32_t size = 0;

    const RegisterOperand* begin() const { return operands.data(); }
    const RegisterOperand* end() const { return operands.data() + size; }
};

// The register fields of an instruction, or nothing when they are not known. Which fields name
// registers is checked against nvdisasm; tests/ampere_bench (--high-registers) runs them.
inline std::optional<RegisterOperands> FindRegisterOperands(const Instruction& instruction) {
    RegisterOperands result;
    const auto operand = [&](uint32_t bit, uint32_t count = 1) {
        result.operands[result.size++] = {bit, count};
    };
    // Texture vectors have up to four registers and are aligned to their size rounded up to a
    // power of two, so the register number bounds the length.
    const auto texture_vector = [&](uint32_t bit) {
        const uint32_t reg = instruction.Bits(bit, 8);
        operand(bit, std::min(reg % 4 == 0 ? 4U : reg % 2 == 0 ? 2U : 1U, 255 - std::min(reg, 254U)));
    };
    const uint32_t opcode = instruction.Bits(0, 12);
    switch (opcode) {
    case 0xa02:
    case 0xc3e:
    case 0x802:
    case 0xb08:
    case 0xd08:
    case 0x908:
    case 0x919:
    case 0x806: // VOTE
    case 0x845:
    case 0x906:
    case 0xa13:
    case 0xa45:
    case 0xb07:
    case 0xc02:
    case 0xc13:
    case 0xc45:
    case 0xd00:
    case 0xd06:
    case 0xd09:
        operand(16);
        break;
    case 0xa0c:
    case 0x804:
    case 0x80b:
    case 0x80c:
    case 0xa0b:
    case 0xc0b:
    case 0xc0c:
    case 0x434: // HSETP2
    case 0x634:
    case 0x3c2: // R2UR, to a uniform register
    case 0x3c4: // REDUX, to a uniform register
        operand(24);
        break;
    case 0x20c:
    case 0x20b:
    case 0x234:
        operand(24);
        operand(32);
        break;
    case 0x807:
    case 0xa07:
    case 0xc07:
    case 0x808:
    case 0x920:
    case 0xa08:
    case 0xc08:
    case 0x923:
    case 0x820:
    case 0xa20:
    case 0x421:
    case 0x803: // P2R: the predicates are merged into Ra
    case 0x809:
    case 0xa09:
    case 0xc09:
    case 0x80a:
    case 0xa0a:
    case 0xc0a:
    case 0xa17:
    case 0x821:
    case 0xa21:
    case 0xc20:
    case 0xe21:
    case 0x832:
    case 0xa32:
    case 0x840:
    case 0xf89: // SHFL with an immediate lane and mask
        operand(16);
        operand(24);
        break;
    case 0x207:
    case 0x208:
    case 0x220:
    case 0x221:
    case 0x209:
    case 0x20a:
    case 0x217:
    case 0x232:
    case 0x240:
    case 0x589: // SHFL
    case 0x38c: // ATOMS
        operand(16);
        operand(24);
        operand(32);
        break;
    case 0x805:
        operand(16, 2);
        break;
    case 0xc17:
    case 0x817:
        operand(16);
        operand(24);
        break;
    case 0xa24:
    case 0xc24: // IMAD with a uniform multiplier: Rd, Ra and the addend Rc are registers
    case 0xa23:
    case 0x623:
    case 0x423:
    case 0xc23:
    case 0xe23:
    case 0xe24:
    case 0x816: // PRMT
    case 0x822: // FSWZADD
    case 0x827:
    case 0xa27:
    case 0x989: // SHFL with an immediate lane
    case 0x431:
    case 0x631:
    case 0xa31:
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x621:
        operand(16);
        operand(24);
        break;
    case 0x321:
        operand(16, instruction.Bits(74, 2) + 1);
        operand(24);
        operand(32);
        break;
    case 0x322: // AST: attribute offset in Ra, data in Rb, vertex in Rc.
        operand(24);
        operand(32, instruction.Bits(74, 2) + 1);
        operand(64);
        break;
    case 0x927:
        operand(24);
        operand(32);
        break;
    case 0xb82: { // LDC
        const uint32_t width = instruction.Bits(73, 3);
        operand(16, width == 6 ? 4 : width == 5 ? 2 : 1);
        operand(24);
        break;
    }
    case 0x3a1: // MATCH, with a 32-bit mask result
        operand(16);
        operand(24, instruction.Bits(73, 3) == 5 ? 2 : 1);
        break;
    case 0x3a8: // ATOMG: result in Rd, address in Ra (64-bit with .E), data in Rb.
    case 0x3a9: // ATOMG.CAS: also the new value in Rc.
        operand(16);
        operand(24, instruction.Bits(72, 1) ? 2 : 1);
        operand(32);
        if (opcode == 0x3a9)
            operand(64);
        break;
    case 0xb60: // Texture operations: results in Rd and Rd2, the vectors Ra and Rb.
    case 0xf60:
    case 0x361:
    case 0xb63:
    case 0xf63:
    case 0x364:
    case 0xb66:
    case 0xf66:
    case 0x367:
    case 0xb69:
    case 0xf69:
    case 0x36a:
        texture_vector(16);
        texture_vector(24);
        texture_vector(32);
        texture_vector(64);
        break;
    case 0xb97: // SULD
        texture_vector(16);
        texture_vector(24);
        break;
    case 0xb9b: // SUST
        texture_vector(24);
        texture_vector(32);
        break;
    case 0x998: // SULD with the handle in a register
        texture_vector(16);
        texture_vector(24);
        operand(64);
        break;
    case 0x99c: // SUST with the handle in a register
        texture_vector(24);
        texture_vector(32);
        operand(64);
        break;
    case 0xb6f: // TXQ
    case 0xf6f:
    case 0x370:
        texture_vector(16);
        texture_vector(24);
        texture_vector(64);
        break;
    case 0x9a8: // ATOMG: result in Rd, 64-bit address in Ra or a uniform register, data in Rb.
        operand(16);
        operand(24, 2);
        operand(32);
        break;
    case 0x38d: // ATOMS.CAS: result in Rd, address in Ra, compare in Rb, new value in Rc.
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0xb6c:
    case 0xf6c: // TXD: results in Rd/Rd+1 and the second pair, coordinates in Ra (Ra+2 is the layer
                // of ARRAY_2D), gradients in Rb..Rb+3.
        operand(16, 2);
        operand(24, instruction.Bits(61, 3) == 5 ? 3 : 2);
        operand(32, 4);
        operand(64, 2);
        break;
    case 0x224:
    case 0x223:
    case 0x226:
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0x81a:
        operand(16);
        operand(24);
        break;
    case 0x308:
    case 0x202:
    case 0x243:
    case 0x245:
    case 0x305:
    case 0x306:
    case 0x307:
    case 0x213:
    case 0x300:
    case 0x301:
    case 0x304:
    case 0x309:
        operand(16);
        operand(32);
        break;
    case 0xb05:
    case 0xd05:
        operand(16);
        break;
    case 0x59f:
        operand(24, instruction.Bits(61, 3) == 1 ? 1 : instruction.Bits(61, 3) == 5 ? 3 : 2);
        operand(32);
        break;
    case 0x98e:
        operand(24, instruction.Bits(72, 1) ? 2 : 1);
        operand(32, instruction.Bits(73, 3) == 2 || instruction.Bits(73, 3) == 5 ? 2 : 1);
        break;
    case 0x310: // F2F, F2I and I2F with a 64-bit side: the result's size is at 75, the source's at 84.
    case 0x311:
    case 0x312:
        operand(16, instruction.Bits(75, 2) == 3 ? 2 : 1);
        operand(32, instruction.Bits(84, 2) == 3 ? 2 : 1);
        break;
    case 0xa28:
    case 0x629:
        operand(16, 2);
        operand(24, 2);
        break;
    case 0x228:
        operand(16, 2);
        operand(24, 2);
        operand(32, 2);
        break;
    case 0x22b:
        operand(16, 2);
        operand(24, 2);
        operand(32, 2);
        operand(64, 2);
        break;
    case 0xa2b:
    case 0x62b:
    case 0x229:
        operand(16, 2);
        operand(24, 2);
        operand(64, 2);
        break;
    case 0x21a:
        operand(16);
        operand(24);
        operand(32);
        break;
    case 0x433:
    case 0x633:
        operand(16);
        operand(24);
        break;
    case 0x233:
        operand(16);
        operand(24);
        operand(32);
        break;
    case 0x810:
    case 0xa10:
    case 0xc10:
    case 0x812:
    case 0xa12: // LOP3.LUT, constant buffer and uniform B: no register in B's field
    case 0xc12:
    case 0x824:
    case 0x823:
    case 0x831:
    case 0x424:
    case 0x624:
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x230:
    case 0x231:
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0x419:
    case 0x819:
    case 0xc19: // SHF with a uniform shift amount: Rd and the low and high words are registers
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x210:
    case 0x211:
    case 0x212:
    case 0x219: // SHF, register form: Rd, low word, shift amount, high word
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0xa11:
    case 0x811:
    case 0xc11:
    case 0xa19:
    case 0x430:
    case 0x630:
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x225:
    case 0x227:
    case 0x625:
    case 0x825:
        operand(16, opcode == 0x227 ? 1 : 2);
        operand(24);
        if (opcode == 0x225 || opcode == 0x227) {
            operand(32);
            operand(64, 2);
        }
        if (opcode == 0x625)
            operand(64);
        if (opcode == 0x825)
            operand(64, 2);
        break;
    case 0x83b:
        operand(16, 1U << instruction.Bits(72, 2));
        operand(24);
        break;
    case 0x23c:
        operand(16, 2);
        operand(24, instruction.Bits(75, 1) ? 4 : 2);
        operand(32, instruction.Bits(75, 1) ? 2 : 1);
        operand(64, 2);
        break;
    case 0x388:
    case 0x984:
    case 0x988: {
        const uint32_t width = instruction.Bits(73, 3), count = width == 6 ? 4 : width == 5 ? 2 : 1;
        operand(opcode == 0x984 ? 16 : 32, count);
        operand(24);
        break;
    }
    case 0x387:
    case 0x983:
    case 0x987: {
        const uint32_t width = instruction.Bits(73, 3), count = width == 6 ? 4 : width == 5 ? 2 : 1;
        operand(opcode == 0x983 ? 16 : 32, count);
        operand(24);
        break;
    }
    case 0x381:
    case 0x386:
    case 0x981:
    case 0x986: {
        const uint32_t width = instruction.Bits(73, 3), count = width == 6 ? 4 : width == 5 ? 2 : 1;
        operand(opcode == 0x386 || opcode == 0x986 ? 32 : 16, count);
        operand(24, opcode == 0x381 || opcode == 0x386 || instruction.Bits(90, 1) ? 2 : 1);
        break;
    }
    // No general register: predicates, uniform registers, barriers and reconvergence.
    case 0x287:
    case 0x887:
    case 0x28c:
    case 0x88c:
    case 0x299:
    case 0x499:
    case 0x899:
    case 0x89a:
    case 0x2a4:
    case 0x4a4:
    case 0x8a4:
    case 0x2a5:
    case 0x8a5:
    case 0x290:
    case 0x890:
    case 0x291:
    case 0x891:
    case 0x292:
    case 0x892:
    case 0x896:
    case 0x2bd:
    case 0x2be:
    case 0x2bf:
    case 0x81c:
    case 0x89c:
    case 0x882:
    case 0x883:
    case 0x886:
    case 0x918:
    case 0x941:
    case 0x942:
    case 0x945:
    case 0x948:
    case 0x95b:
    case 0x9c3:
    case 0xab9:
    case 0xabb:
    case 0xb1d:
    case 0xc82:
        break;
    default:
        return std::nullopt;
    }
    return result;
}

// TEX, TLD4, TLD, TMML, TXD and TXQ: these also write the registers named at bit 64.
inline bool IsTextureOperation(const Instruction& instruction) {
    const uint32_t operation = instruction.Bits(0, 9);
    return operation >= 0x160 && operation <= 0x170;
}
struct RegisterPressure {
    Instruction instruction;
    std::vector<uint64_t> prefix, suffix;
    bool valid = true;
};
inline uint64_t NativeRegisterCopy(uint32_t destination_bank, uint32_t destination, uint32_t source_bank, uint32_t source) {
    return 0x5c98000000070000ULL | (uint64_t{10} << 44) | destination | (uint64_t{destination_bank} << 8) |
           (uint64_t{source_bank} << 10) | (uint64_t{source} << 20);
}
// Preserve high guest registers in SSA while borrowing aligned low quartets
// for one native instruction. The expanded instruction owns its temporary bank.
inline RegisterPressure PrepareRegisterPressure(const Instruction& input, uint32_t reserved) {
    RegisterPressure result{input};
    const auto operands = FindRegisterOperands(input);
    if (!operands || reserved < 4 || reserved > 246 || (reserved & 3)) {
        result.valid = false;
        return result;
    }
    std::array<bool, 256> used{};
    std::array<bool, 64> groups{};
    for (const auto [bit, count] : *operands) {
        const uint32_t reg = input.Bits(bit, 8);
        if (reg == 255)
            continue;
        if (reg + count > 255 ||
            (reg < reserved && reg + count > reserved) ||
            (reg >= reserved && reg / 4 != (reg + count - 1) / 4)) {
            result.valid = false;
            return result;
        }
        for (uint32_t component = 0; component < count; ++component) {
            used[reg + component] = true;
            if (reg + component >= reserved)
                groups[(reg + component) / 4] = true;
        }
    }
    std::array<uint32_t, 64> mapped{};
    for (uint32_t group = 0; group < groups.size(); ++group) {
        if (!groups[group])
            continue;
        uint32_t borrow = reserved;
        while (borrow >= 4) {
            borrow -= 4;
            if (!used[borrow] && !used[borrow + 1] && !used[borrow + 2] && !used[borrow + 3])
                break;
        }
        if (used[borrow] || used[borrow + 1] || used[borrow + 2] || used[borrow + 3]) {
            result.valid = false;
            return result;
        }
        mapped[group] = borrow;
        for (uint32_t component = 0; component < 4; ++component) {
            const uint32_t low = borrow + component, high = group * 4 + component;
            used[low] = true;
            result.prefix.push_back(NativeRegisterCopy(2, low, 0, low));
            result.prefix.push_back(NativeRegisterCopy(0, low, 1, high));
            result.suffix.push_back(NativeRegisterCopy(1, high, 0, low));
            result.suffix.push_back(NativeRegisterCopy(0, low, 2, low));
        }
    }
    for (const auto [bit, count] : *operands) {
        const uint32_t reg = input.Bits(bit, 8);
        if (reg == 255 || !groups[reg / 4])
            continue;
        const uint32_t replacement = mapped[reg / 4] + reg % 4;
        const uint32_t word = bit / 32, shift = bit % 32;
        result.instruction.words[word] =
            (result.instruction.words[word] & ~(255U << shift)) | (replacement << shift);
    }
    return result;
}
} // namespace Shader::Ampere
