// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include "yuzu_shader_recompiler/frontend/ampere/instruction.h"
#include "yuzu_shader_recompiler/frontend/ir/condition.h"
#include "yuzu_shader_recompiler/frontend/ir/pred.h"
#include "yuzu_shader_recompiler/frontend/ir/reg.h"

// Fields shared by Ampere instructions (Volta encoding, sm_70 to sm_89). The layout follows
// NVIDIA's disassembler (nvdisasm -b SM86), and Mesa's NAK encoder for the operand forms.
//
//   0-11   opcode; for ALU instructions bits 0-8 are the operation and 9-11 the operand form
//   12-14  guard predicate, 15 negates it (a uniform predicate for uniform datapath instructions)
//   16-23  destination register (6 bits, a uniform register, for uniform datapath instructions)
//   24-31  operand A, 32-63 operand B or C (register, uniform register, immediate or constant
//          buffer word), 64-71 the other register operand
//   105-127 scheduling: stall counts, scoreboards and reuse flags; no effect on the result

namespace Shader::Ampere {

/// Uniform registers UR0-UR62 are R256-R318 in the IR; URZ (63) reads zero
constexpr uint32_t UNIFORM_REG_BASE = 256;
constexpr uint32_t URZ = 63;

inline uint64_t Bits64(const Instruction& inst, uint32_t offset, uint32_t count) {
    uint64_t value = 0;
    for (uint32_t i = 0; i < count; i += 32) {
        const uint32_t chunk = count - i < 32 ? count - i : 32;
        value |= uint64_t{inst.Bits(offset + i, chunk)} << i;
    }
    return value;
}

inline int64_t SignedBits64(const Instruction& inst, uint32_t offset, uint32_t count) {
    const uint64_t value = Bits64(inst, offset, count);
    const uint64_t sign = uint64_t{1} << (count - 1);
    return static_cast<int64_t>((value ^ sign) - sign);
}

/// Instructions of the uniform datapath: they read and write uniform registers and predicates,
/// and their guard is a uniform predicate
constexpr bool IsUniformDatapath(uint32_t opcode) {
    switch (opcode & 0x1ff) {
    case 0x082: // UMOV
    case 0x083: // UP2UR
    case 0x084: // UR2UP
    case 0x087: // USEL
    case 0x08c: // UISETP
    case 0x090: // UIADD3
    case 0x091: // ULEA
    case 0x092: // ULOP3
    case 0x093: // ULOP
    case 0x096: // UPRMT
    case 0x099: // USHF
    case 0x09a: // USGXT
    case 0x09b: // UBMSK
    case 0x09c: // UPLOP3
    case 0x0a4: // UIMAD
    case 0x0a5: // UIMAD.WIDE
    case 0x0b9: // ULDC
    case 0x0bb: // ULDC, indexed
    case 0x0bd: // UFLO
    case 0x0be: // UBREV
    case 0x0bf: // UPOPC
        return true;
    default:
        return false;
    }
}

inline IR::Reg RegisterOf(uint32_t index, bool uniform) {
    if (uniform) {
        return index == URZ ? IR::Reg::RZ : static_cast<IR::Reg>(UNIFORM_REG_BASE + index);
    }
    return static_cast<IR::Reg>(index);
}

struct PredOperand {
    uint32_t index;
    bool negated;
    bool uniform;

    [[nodiscard]] bool IsAlways() const noexcept {
        return index == 7 && !negated;
    }
    [[nodiscard]] bool IsNever() const noexcept {
        return index == 7 && negated;
    }
    [[nodiscard]] IR::Pred Pred() const noexcept {
        const uint32_t base = uniform ? static_cast<uint32_t>(IR::Pred::UP0) : 0;
        return static_cast<IR::Pred>(base + index);
    }
    [[nodiscard]] IR::Condition Condition() const noexcept {
        if (index == 7) {
            return IR::Condition{!negated};
        }
        return IR::Condition{Pred(), negated};
    }
};

inline PredOperand PredAt(const Instruction& inst, uint32_t index_bit, uint32_t not_bit, bool uniform) {
    return PredOperand{inst.Bits(index_bit, 3), inst.Bits(not_bit, 1) != 0, uniform};
}

inline PredOperand Guard(const Instruction& inst) {
    return PredAt(inst, 12, 15, IsUniformDatapath(inst.Bits(0, 12)));
}

/// Instructions with no effect on a single invocation: reconvergence and scheduling
inline bool IsNoOp(const Instruction& inst) {
    switch (inst.Bits(0, 12)) {
    case 0x918: // NOP
    case 0x941: // BSYNC
    case 0x942: // BREAK
    case 0x945: // BSSY
    case 0x946: // YIELD
    case 0x148: // WARPSYNC, register mask
    case 0x948: // WARPSYNC, immediate mask
    case 0x91a: // DEPBAR: the IR's data dependencies already order the results
    case 0x9af: // LDGDEPBAR
        return true;
    default:
        return false;
    }
}

/// Whether an instruction may write the register, for following a value back a few instructions
inline bool WritesRegister(const Instruction& inst, uint32_t reg, bool uniform) {
    const uint32_t opcode = inst.Bits(0, 12);
    if (IsNoOp(inst)) {
        return false;
    }
    const bool uniform_op = IsUniformDatapath(opcode) || opcode == 0x3c2 /*R2UR*/ ||
                            opcode == 0x9c3 /*S2UR*/ || opcode == 0x886 /*VOTEU*/ ||
                            opcode == 0x3c4 /*REDUX*/;
    if (uniform != uniform_op) {
        return false;
    }
    switch (opcode & 0x1ff) {
    // No register result: bits 16-23 hold something else
    case 0x00b: // FSETP
    case 0x00c: // ISETP
    case 0x01c: // PLOP3
    case 0x02a: // DSETP
    case 0x034: // HSETP2
    case 0x08c: // UISETP
    case 0x09c: // UPLOP3
    case 0x122: // AST
    case 0x186: // STG
    case 0x187: // STL
    case 0x188: // STS
    case 0x18e: // RED
    case 0x11d: // BAR
    case 0x192: // MEMBAR
    case 0x147: // BRA
    case 0x14d: // EXIT
        return false;
    default:
        break;
    }
    const uint32_t dest = uniform ? inst.Bits(16, 6) : inst.Bits(16, 8);
    uint32_t count = 1;
    switch (opcode & 0x1ff) {
    case 0x025: // IMAD.WIDE
    case 0x0a5: // UIMAD.WIDE
    case 0x0b9: // ULDC (.64)
        count = 2;
        break;
    case 0x181: // LDG
    case 0x182: // LDC
    case 0x183: // LDL
    case 0x184: // LDS
    case 0x160: // TEX
    case 0x161: // TEX.B
    case 0x163: // TLD4
    case 0x166: // TLD
    case 0x167: // TLD.B
    case 0x16f: // TXQ
    case 0x197: // SULD
        count = 4;
        break;
    default:
        break;
    }
    return reg >= dest && reg < dest + count;
}

} // namespace Shader::Ampere
