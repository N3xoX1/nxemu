// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Conditional comparisons (CCMP, CCMN, FCCMP): the flags of a comparison if a condition holds, else a constant.
// The operands of the comparison can be selected on the same condition. A condition that says the same of the
// flags of the operands selected when it fails and of the constant can read the comparison alone.
#pragma once

#include "aot_ir_types.h"

#include <bit>
#include <cmath>
#include <optional>

#include "dynarmic/ir/opcodes.h"

namespace NxCpu::Aot::Internal {

inline bool ConditionHolds(u32 cond, u32 nzcv) {
    const bool n = nzcv >> 31 & 1, z = nzcv >> 30 & 1, c = nzcv >> 29 & 1, v = nzcv >> 28 & 1;
    bool r = true;
    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = !z && n == v; break;
    default: return true;
    }
    return (cond & 1) ? !r : r;
}

struct FlagChain {
    u32 compare = 0;            // the comparison
    u32 cond = 14;              // its flags count if this holds
    u32 other = 0;              // the flags otherwise
    u32 failed = 0, known = 0;  // what the comparison itself gives otherwise, as far as known
    u32 select = 0;             // the instruction that chooses
    ArgRec held[2];             // what the comparison reads if the condition holds

    bool SameResult(u32 consumer) const {
        const bool want = ConditionHolds(consumer, other);
        for (u32 f = 0; f < 16; ++f) {
            if (((f << 28 ^ failed) & known) == 0 && ConditionHolds(consumer, f << 28) != want) return false;
        }
        return true;
    }
};

// The flags that a comparison of constants gives, if this is known
inline std::optional<u32> FlagsOfConstants(const InstRec& compare, u64 a, u64 b) {
    using Op = Dynarmic::IR::Opcode;
    const auto ordered = [](auto x, auto y) -> std::optional<u32> {
        const auto plain = [](auto v) { return v == 0 || std::isnormal(v); };
        if (!plain(x) || !plain(y)) return std::nullopt;
        return x == y ? 0x60000000u : x < y ? 0x80000000u : 0x20000000u;
    };
    const auto sum = [&](auto x, auto y, u64 carry) -> std::optional<u32> {
        using T = decltype(x);
        const int top = sizeof(T) * 8 - 1;
        const T r = static_cast<T>(x + y + static_cast<T>(carry));
        const bool c = r < x || (carry && r == x), v = (~(x ^ y) & (x ^ r)) >> top & 1;
        return (r >> top ? 1u << 31 : 0) | (r == 0 ? 1u << 30 : 0) | (c ? 1u << 29 : 0) | (v ? 1u << 28 : 0);
    };
    switch (static_cast<Op>(compare.opcode)) {
    case Op::FPCompare32: return ordered(std::bit_cast<float>(static_cast<u32>(a)), std::bit_cast<float>(static_cast<u32>(b)));
    case Op::FPCompare64: return ordered(std::bit_cast<double>(a), std::bit_cast<double>(b));
    case Op::Sub32: return sum(static_cast<u32>(a), static_cast<u32>(~b), compare.args[2].imm);
    case Op::Sub64: return sum(a, ~b, compare.args[2].imm);
    case Op::Add32: return sum(static_cast<u32>(a), static_cast<u32>(b), compare.args[2].imm);
    case Op::Add64: return sum(a, b, compare.args[2].imm);
    default: return std::nullopt;
    }
}

// The conditional comparison whose flags the SetNZCV `set` of a block starting at `first` writes
inline std::optional<FlagChain> ReadFlagChain(const FunctionIR& fn, u32 first, u32 set) {
    using Op = Dynarmic::IR::Opcode;
    const auto is = [](const InstRec& i, Op o) { return i.opcode == static_cast<u16>(o); };
    if (fn.insts[set].args[0].kind != 1) return std::nullopt;
    const u32 at = fn.insts[set].args[0].ref;
    const InstRec& select = fn.insts[at];
    if (!is(select, Op::ConditionalSelectNZCV) || select.args[0].imm >= 14 || select.args[1].kind != 1 || select.args[2].kind != 1) return std::nullopt;
    const InstRec& other = fn.insts[select.args[2].ref];
    if (!is(other, Op::NZCVFromPackedFlags) || other.args[0].kind != 2) return std::nullopt;
    FlagChain chain;
    chain.cond = static_cast<u32>(select.args[0].imm);
    chain.other = static_cast<u32>(other.args[0].imm);
    chain.compare = select.args[1].ref;
    chain.select = at;
    const InstRec& flags = fn.insts[chain.compare];
    if (is(flags, Op::GetNZCVFromOp)) {
        if (flags.args[0].kind != 1) return std::nullopt;
        chain.compare = flags.args[0].ref;
        const InstRec& op = fn.insts[chain.compare];
        const bool sub = is(op, Op::Sub32) || is(op, Op::Sub64);
        if (!(sub || is(op, Op::Add32) || is(op, Op::Add64)) || op.args[2].kind != 2 || op.args[2].imm != (sub ? 1 : 0)) return std::nullopt;
    } else if (!is(flags, Op::FPCompare32) && !is(flags, Op::FPCompare64)) {
        return std::nullopt;
    }
    // The selects from here on read the same flags
    u32 since = at;
    while (since > first && !is(fn.insts[since - 1], Op::A64SetNZCV) && !is(fn.insts[since - 1], Op::A64SetNZCVRaw)) --since;
    const InstRec& compare = fn.insts[chain.compare];
    ArgRec failed[2];
    for (int a = 0; a < 2; ++a) {
        failed[a] = chain.held[a] = compare.args[a];
        if (failed[a].kind != 1 || failed[a].ref < since) continue;
        const InstRec& v = fn.insts[failed[a].ref];
        if ((is(v, Op::ConditionalSelect32) || is(v, Op::ConditionalSelect64)) && v.args[0].imm == chain.cond) {
            failed[a] = v.args[2];
            chain.held[a] = v.args[1];
        }
    }
    if (failed[0].kind == 2 && failed[1].kind == 2) {
        if (const std::optional<u32> f = FlagsOfConstants(compare, failed[0].imm, failed[1].imm)) {
            chain.failed = *f;
            chain.known = 0xF0000000u;
        }
    } else if (failed[0].kind == 1 && failed[1].kind == 1 && (is(compare, Op::Sub32) || is(compare, Op::Sub64))) {
        if (failed[0].ref == failed[1].ref) {
            chain.failed = 0x60000000u;
            chain.known = 0xF0000000u;
        }
    }
    return chain;
}

}  // namespace NxCpu::Aot::Internal
