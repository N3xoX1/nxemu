// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/value.h"

namespace NxCpu::Aot {
// Resolve only targets proved by this block's SSA, or guarded jump tables whose
// dynamic target is still verified at runtime before branching locally.
struct LocalBranch {
    u64 yes, no;
    u32 cond;
};

template<class Local>
std::optional<LocalBranch> ResolveLocalBranch(Dynarmic::IR::Block& block, Local local) {
    namespace IR = Dynarmic::IR;
    using Op = IR::Opcode;
    const IR::Inst* pc = nullptr;
    for (const Dynarmic::IR::Inst& inst : block) {
        if (inst.GetOpcode() == Op::A64SetPC) {
            if (pc) return {};
            pc = &inst;
        }
    }
    if (!pc) return {};
    const Dynarmic::IR::Value target = pc->GetArg(0);
    const auto valid = [&](u64 address) { return address && !(address & 3) && local(address); };
    if (target.IsImmediate()) {
        const u64 address = target.GetImmediateAsU64();
        if (valid(address)) return LocalBranch{address, address, 0};
        return {};
    }
    const Dynarmic::IR::Inst* select = target.GetInstRecursive();
    if (select->GetOpcode() != Op::ConditionalSelect64 ||
        !select->GetArg(1).IsImmediate() || !select->GetArg(2).IsImmediate()) return {};
    const u64 yes = select->GetArg(1).GetImmediateAsU64();
    const u64 no = select->GetArg(2).GetImmediateAsU64();
    if (!valid(yes) || !valid(no)) return {};
    // Re-evaluate the condition at the terminal only if guest flags cannot
    // have changed. Keep the original select for the visible scratch GPR.
    bool seen = false;
    for (const Dynarmic::IR::Inst& inst : block) {
        if (&inst == select) seen = true;
        else if (seen && inst.GetOpcode() != Op::A64SetX && inst.GetOpcode() != Op::A64SetPC &&
                 inst.GetOpcode() != Op::Identity) return {};
    }
    if (!seen) return {};
    return LocalBranch{yes, no, static_cast<u32>(select->GetArg(0).GetCond())};
}

// Extract an unsigned upper bound (count = N + 1) from a CMP idx, #N followed by B.HI / B.LS.
// Returns count in [2, 256] if the block ends with an immediate unsigned compare against N.
inline uint32_t ExtractSwitchBound(Dynarmic::IR::Block& block, u32 cond, bool branch_taken_is_in_bounds) {
    namespace IR = Dynarmic::IR;
    using Op = IR::Opcode;
    // HI = 8 (unsigned >), LS = 9 (unsigned <=), CS/HS = 2 (unsigned >=), CC/LO = 3 (unsigned <)
    const bool is_hi = (cond == 8 && !branch_taken_is_in_bounds) || (cond == 9 && branch_taken_is_in_bounds);
    const bool is_hs = (cond == 2 && !branch_taken_is_in_bounds) || (cond == 3 && branch_taken_is_in_bounds);
    if (!is_hi && !is_hs) return 0;
    const IR::Inst* set_nzcv = nullptr;
    for (const Dynarmic::IR::Inst& inst : block) {
        if (inst.GetOpcode() == Op::A64SetNZCV || inst.GetOpcode() == Op::A64SetNZCVRaw) {
            set_nzcv = &inst;
        }
    }
    if (!set_nzcv || set_nzcv->GetArg(0).IsImmediate()) return 0;
    const IR::Inst* nzcv = set_nzcv->GetArg(0).GetInstRecursive();
    if (nzcv->GetOpcode() != Op::GetNZCVFromOp || nzcv->GetArg(0).IsImmediate()) return 0;
    const IR::Inst* sub = nzcv->GetArg(0).GetInstRecursive();
    if (sub->GetOpcode() != Op::Sub32 && sub->GetOpcode() != Op::Sub64) return 0;
    if (!sub->GetArg(1).IsImmediate() || !sub->GetArg(2).IsImmediate()) return 0;
    if (sub->GetArg(2).GetImmediateAsU64() != 1) return 0;  // standard SUB/CMP carry_in = 1
    const u64 imm = sub->GetArg(1).GetImmediateAsU64();
    const u64 count = is_hi ? (imm + 1) : imm;
    if (count < 2 || count > 256) return 0;
    return static_cast<uint32_t>(count);
}

// Recognize LLVM AArch64 switch jump tables:
//   base_pc + (ZeroOrSignExtend(ReadMem8/16/32(table_addr + idx_scaled)) << shift) -> BR
// Only returns targets when every entry in [0, count) yields a valid local 4-byte-aligned PC.
// Runtime code still computes the dynamic target from guest memory and guards every jump with
// an exact target equality check, falling back to dynamic IndirectJump on any mismatch.
template<class ReadBytes, class Local>
std::vector<u64> ResolveLocalJumpTable(Dynarmic::IR::Block& block, uint32_t count,
                                       ReadBytes read_bytes, Local local) {
    namespace IR = Dynarmic::IR;
    using Op = IR::Opcode;
    if (count < 2 || count > 256) return {};
    const IR::Inst* pc = nullptr;
    for (const Dynarmic::IR::Inst& inst : block) {
        if (inst.GetOpcode() == Op::A64SetPC) {
            if (pc) return {};
            pc = &inst;
        }
    }
    if (!pc || pc->GetArg(0).IsImmediate()) return {};
    const IR::Inst* add = pc->GetArg(0).GetInstRecursive();
    if (add->GetOpcode() != Op::Add64) return {};
    if (!add->GetArg(2).IsImmediate() || add->GetArg(2).GetImmediateAsU64() != 0) return {};

    u64 base_pc = 0;
    const IR::Inst* off_inst = nullptr;
    if (add->GetArg(0).IsImmediate() && !add->GetArg(1).IsImmediate()) {
        base_pc = add->GetArg(0).GetImmediateAsU64();
        off_inst = add->GetArg(1).GetInstRecursive();
    } else if (add->GetArg(1).IsImmediate() && !add->GetArg(0).IsImmediate()) {
        base_pc = add->GetArg(1).GetImmediateAsU64();
        off_inst = add->GetArg(0).GetInstRecursive();
    } else {
        return {};
    }

    uint32_t shift = 0;
    if (off_inst->GetOpcode() == Op::LogicalShiftLeft64) {
        if (off_inst->GetArg(0).IsImmediate() || !off_inst->GetArg(1).IsImmediate()) return {};
        shift = static_cast<uint32_t>(off_inst->GetArg(1).GetImmediateAsU64());
        if (shift > 4) return {};
        off_inst = off_inst->GetArg(0).GetInstRecursive();
    }

    bool is_signed = false;
    uint32_t elem_bytes = 0;
    // Unwrap zero/sign extensions around A64ReadMemory8/16/32
    for (int depth = 0; depth < 4 && off_inst; ++depth) {
        const Op op = off_inst->GetOpcode();
        if (op == Op::ZeroExtendWordToLong || op == Op::ZeroExtendHalfToLong || op == Op::ZeroExtendByteToLong ||
            op == Op::ZeroExtendHalfToWord || op == Op::ZeroExtendByteToWord) {
            if (off_inst->GetArg(0).IsImmediate()) return {};
            off_inst = off_inst->GetArg(0).GetInstRecursive();
        } else if (op == Op::SignExtendWordToLong || op == Op::SignExtendHalfToLong || op == Op::SignExtendByteToLong ||
                   op == Op::SignExtendHalfToWord || op == Op::SignExtendByteToWord) {
            is_signed = true;
            if (off_inst->GetArg(0).IsImmediate()) return {};
            off_inst = off_inst->GetArg(0).GetInstRecursive();
        } else if (op == Op::A64ReadMemory8) {
            elem_bytes = 1;
            break;
        } else if (op == Op::A64ReadMemory16) {
            elem_bytes = 2;
            break;
        } else if (op == Op::A64ReadMemory32) {
            elem_bytes = 4;
            break;
        } else {
            return {};
        }
    }
    if (elem_bytes == 0 || !off_inst || off_inst->GetArg(1).IsImmediate()) return {};
    const IR::Inst* addr_add = off_inst->GetArg(1).GetInstRecursive();
    if (addr_add->GetOpcode() != Op::Add64) return {};
    if (!addr_add->GetArg(2).IsImmediate() || addr_add->GetArg(2).GetImmediateAsU64() != 0) return {};

    u64 table_addr = 0;
    if (addr_add->GetArg(0).IsImmediate() && !addr_add->GetArg(1).IsImmediate()) {
        table_addr = addr_add->GetArg(0).GetImmediateAsU64();
    } else if (addr_add->GetArg(1).IsImmediate() && !addr_add->GetArg(0).IsImmediate()) {
        table_addr = addr_add->GetArg(1).GetImmediateAsU64();
    } else {
        return {};
    }

    const size_t total_bytes = static_cast<size_t>(count) * elem_bytes;
    std::vector<uint8_t> raw(total_bytes);
    if (!read_bytes(table_addr, raw.data(), total_bytes)) return {};

    std::vector<u64> targets;
    targets.reserve(count);
    for (uint32_t idx = 0; idx < count; ++idx) {
        int64_t rel = 0;
        if (elem_bytes == 1) {
            rel = is_signed ? static_cast<int64_t>(static_cast<int8_t>(raw[idx]))
                            : static_cast<int64_t>(raw[idx]);
        } else if (elem_bytes == 2) {
            uint16_t v = 0;
            std::memcpy(&v, raw.data() + idx * 2, 2);
            rel = is_signed ? static_cast<int64_t>(static_cast<int16_t>(v))
                            : static_cast<int64_t>(v);
        } else {
            uint32_t v = 0;
            std::memcpy(&v, raw.data() + idx * 4, 4);
            rel = is_signed ? static_cast<int64_t>(static_cast<int32_t>(v))
                            : static_cast<int64_t>(v);
        }
        const u64 tgt = base_pc + static_cast<u64>(rel << shift);
        if (!tgt || (tgt & 3) != 0 || !local(tgt)) return {};
        targets.push_back(tgt);
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    if (targets.empty() || targets.size() > 256) return {};
    return targets;
}
} // namespace NxCpu::Aot
