// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Control flow of a Switch 2 program's own Ampere instructions, built into the Maxwell frontend's
// graph so the structurizer and the rest of the translator are shared.
//
// Ampere has no SSY/SYNC or PBK/BRK stack. Its convergence barriers (BSSY, BSYNC, BREAK, WARPSYNC,
// BMOV) only decide when the threads of a warp run together again; the path each thread takes is
// given by its branches alone. The translated program describes one invocation, so they are
// no-ops here and BRA, BRX, CALL, RET, EXIT and KILL are the whole graph.

#include <algorithm>
#include <bit>
#include <optional>
#include <vector>

#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/ampere_code.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/decoding.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"

namespace Shader::Maxwell::Flow {
namespace {

using Ampere::Instruction;

/// Branch target of the relative offset at bits 32-81 (the low two bits hold .DIV/.CONV)
uint32_t RelativeTarget(uint32_t index, const Instruction& inst) {
    const int64_t offset = Ampere::SignedBits64(inst, 32, 50) & ~int64_t{3};
    if (offset % 16 != 0) {
        throw NotImplementedException("Ampere branch offset {:#x} is not instruction aligned", offset);
    }
    const int64_t target = static_cast<int64_t>(index) + 1 + offset / 16;
    if (target < 0) {
        throw RuntimeError("Ampere branch before the start of the program");
    }
    return static_cast<uint32_t>(target);
}

/// Combines an instruction's guard with the condition flow instructions carry at bits 87-90.
/// Both set is handled by the caller, which splits off the guard first.
std::optional<IR::Condition> FlowCondition(const Instruction& inst, bool ignore_guard = false) {
    const Ampere::PredOperand guard = Ampere::Guard(inst);
    const Ampere::PredOperand cond = Ampere::PredAt(inst, 87, 90, false);
    if ((!ignore_guard && guard.IsNever()) || cond.IsNever()) {
        return std::nullopt;
    }
    if (ignore_guard || guard.IsAlways()) {
        return cond.Condition();
    }
    if (!cond.IsAlways()) {
        throw LogicError("Ampere flow instruction with a guard and a condition");
    }
    return guard.Condition();
}

bool IsFlowInstruction(uint32_t opcode) {
    switch (opcode) {
    case 0x947: // BRA
    case 0x949: // BRX
    case 0x958: // BRXU
    case 0x944: // CALL
    case 0x950: // RET
    case 0x94d: // EXIT
    case 0x95b: // KILL
        return true;
    default:
        return false;
    }
}

/// Whether a CALL.REL.NOINC is a call: the return address (the next instruction) is put in a
/// register shortly before it, for the RET.REL.NODEC that ends the function. NOINC keeps no
/// return stack, so without that it is a plain jump (compilers end loops this way:
/// @P CALL.REL.NOINC to after the loop's back branch).
bool IsLinkedCall(Environment& env, uint32_t index) {
    constexpr uint32_t SEARCH = 32;
    for (uint32_t i = index; i-- > 0 && index - i <= SEARCH;) {
        const Instruction inst = Ampere::ReadAmpereInstruction(env, i);
        // MOV Rd, imm (form 4) with the address of the instruction after the call
        if (inst.Bits(0, 12) == 0x802 && inst.Bits(32, 32) == Ampere::CodeOffset(index + 1)) {
            return true;
        }
    }
    return false;
}

struct BranchTable {
    uint32_t bank;
    uint32_t offset;
    uint32_t entries;
};

/// Finds the constant buffer table an indirect branch reads its target from:
///   IMNMX.U32 Rs, Rx, bound, PT (or LOP3.LUT Rs, Rx, 2^n - 1, RZ, 0xc0,
///     or ISETP.LT.U32.AND P, PT, Rx, bound, PT ; SEL Rs, Rx, bound, P) ;
///   SHF.L.U32 Ri, Rs, 2 (or IMAD.SHL Ri, Rs, 4) ;
///   LDC Rt, c[bank][Ri + offset] ; ... BRX Rt
/// or the same on uniform registers (UISETP, USEL, USHF, ULDC, BRXU).
/// The search walks back through the code that falls through to the branch, past the ends of
/// the blocks that predicated instructions open, and stops at an unconditional flow instruction.
/// A writer found under a predicate fails the search: the value would depend on the path.
std::optional<BranchTable> TrackBranchTable(Environment& env, uint32_t brx, uint32_t target_reg, bool uniform) {
    constexpr uint32_t MAX_DISTANCE = 64;
    const uint32_t begin = brx > MAX_DISTANCE ? brx - MAX_DISTANCE : 0;
    const auto find_writer = [&](uint32_t from, uint32_t reg, bool is_uniform) -> std::optional<uint32_t> {
        for (uint32_t i = from; i-- > begin;) {
            const Instruction inst = Ampere::ReadAmpereInstruction(env, i);
            const Ampere::PredOperand guard = Ampere::Guard(inst);
            if (guard.IsNever()) {
                continue;
            }
            if (IsFlowInstruction(inst.Bits(0, 12)) && guard.IsAlways() &&
                Ampere::PredAt(inst, 87, 90, false).IsAlways()) {
                return std::nullopt;
            }
            if (Ampere::WritesRegister(inst, reg, is_uniform)) {
                if (!guard.IsAlways()) {
                    return std::nullopt;
                }
                return i;
            }
        }
        return std::nullopt;
    };
    const std::optional<uint32_t> load = find_writer(brx, target_reg, uniform);
    if (!load) {
        return std::nullopt;
    }
    const Instruction ldc = Ampere::ReadAmpereInstruction(env, *load);
    const uint32_t ldc_op = ldc.Bits(0, 12);
    // LDC (0xb82) indexed by a register, or ULDC (0xabb) by a uniform register; 32 bits
    if ((ldc_op != 0xb82 && ldc_op != 0xabb) || ldc.Bits(73, 3) != 4) {
        return std::nullopt;
    }
    const bool index_uniform = ldc_op == 0xabb;
    const uint32_t index_reg = ldc.Bits(24, index_uniform ? 6 : 8);
    const uint32_t bank = ldc.Bits(54, 5);
    const int32_t offset = static_cast<int16_t>(ldc.Bits(38, 16));
    const std::optional<uint32_t> shift = find_writer(*load, index_reg, index_uniform);
    if (!shift || offset < 0) {
        return std::nullopt;
    }
    const Instruction shl = Ampere::ReadAmpereInstruction(env, *shift);
    const uint32_t shl_op = shl.Bits(0, 12);
    const uint32_t zero_reg = index_uniform ? 0x3f : 0xff;
    const uint32_t reg_bits = index_uniform ? 6 : 8;
    uint32_t source{};
    // SHF.L.U32 Ri, Rs, 0x2, RZ (or USHF): bit 76 clear is a left shift, bit 80 clear the low word
    if (shl_op == (index_uniform ? 0x899 : 0x819) && shl.Bits(32, 32) == 2 &&
        shl.Bits(64, reg_bits) == zero_reg && shl.Bits(76, 1) == 0 && shl.Bits(80, 1) == 0) {
        source = shl.Bits(24, reg_bits);
    } else if (!index_uniform && shl_op == 0x824 && shl.Bits(32, 32) == 4 && shl.Bits(64, 8) == 0xff) {
        source = shl.Bits(24, 8); // IMAD.SHL.U32 Ri, Rs, 0x4, RZ
    } else {
        return std::nullopt;
    }
    const std::optional<uint32_t> clamp = find_writer(*shift, source, index_uniform);
    if (!clamp) {
        return std::nullopt;
    }
    const Instruction mnmx = Ampere::ReadAmpereInstruction(env, *clamp);
    const uint32_t clamp_op = mnmx.Bits(0, 12);
    uint32_t bound{};
    if (!index_uniform && clamp_op == 0x817 && mnmx.Bits(73, 1) == 0 && mnmx.Bits(87, 4) == 7) {
        bound = mnmx.Bits(32, 32); // IMNMX.U32 Rs, Rx, bound, PT (unsigned minimum)
    } else if (!index_uniform && clamp_op == 0x812 && mnmx.Bits(72, 8) == 0xc0 && mnmx.Bits(64, 8) == 0xff &&
               std::has_single_bit(mnmx.Bits(32, 32) + 1)) {
        bound = mnmx.Bits(32, 32); // LOP3.LUT Rs, Rx, 2^n - 1, RZ, 0xc0 (A & B)
    } else if (clamp_op == (index_uniform ? 0x887 : 0x807) && mnmx.Bits(90, 1) == 0 && *clamp > begin) {
        // SEL Rs, Rx, bound, P right after ISETP.LT.U32.AND P, PT, Rx, bound, PT: an unsigned
        // minimum. The compare has to be the instruction before, so nothing can change P or Rx
        // in between.
        const Instruction setp = Ampere::ReadAmpereInstruction(env, *clamp - 1);
        const bool compare_matches =
            setp.Bits(0, 12) == (index_uniform ? 0x88c : 0x80c) && Ampere::Guard(setp).IsAlways() &&
            setp.Bits(81, 3) == mnmx.Bits(87, 3) &&                  // writes the predicate SEL reads
            setp.Bits(24, reg_bits) == mnmx.Bits(24, reg_bits) &&    // compares the value SEL picks
            setp.Bits(32, 32) == mnmx.Bits(32, 32) &&                // with the same bound
            setp.Bits(76, 3) == 1 && setp.Bits(73, 1) == 0 &&        // LT, unsigned
            setp.Bits(72, 1) == 0 && setp.Bits(74, 2) == 0 &&        // no .EX, AND
            setp.Bits(87, 4) == 7;                                   // with PT
        if (!compare_matches) {
            return std::nullopt;
        }
        bound = mnmx.Bits(32, 32);
    } else {
        return std::nullopt;
    }
    if (bound > 4096) {
        return std::nullopt;
    }
    return BranchTable{bank, static_cast<uint32_t>(offset), bound + 1};
}

} // Anonymous namespace

CFG::AnalysisState CFG::AnalyzeAmpereInst(Block* block, FunctionId function_id, Location pc) {
    const uint32_t index = Ampere::InstructionIndex(pc);
    if (index >= MAX_PROGRAM_SIZE / 16) {
        throw RuntimeError("Ampere program analysis reached instruction {}", index);
    }
    const Instruction inst = Ampere::ReadAmpereInstruction(env, index);
    const uint32_t opcode = inst.Bits(0, 12);
    // A flow instruction with both a guard and its own condition: the guard first, as a
    // conditional block around the instruction, which then only has its condition
    bool split = false;
    if (IsFlowInstruction(opcode) && !Ampere::Guard(inst).IsAlways() && !Ampere::Guard(inst).IsNever() &&
        !Ampere::PredAt(inst, 87, 90, false).IsAlways()) {
        block = SplitAmpereGuard(block, function_id, pc, Ampere::Guard(inst).Condition());
        if (block == nullptr) {
            return AnalysisState::Branch;
        }
        split = true;
    }
    switch (opcode) {
    case 0x947: { // BRA
        const std::optional<IR::Condition> cond = FlowCondition(inst, split);
        if (!cond) {
            return AnalysisState::Continue;
        }
        if (*cond != IR::Condition{true}) {
            block->cond = *cond;
            block->branch_false = AddLabel(block, block->stack, pc + 1, function_id);
        } else {
            block->cond = IR::Condition{true};
        }
        block->branch_true =
            AddLabel(block, block->stack, Ampere::LocationOf(RelativeTarget(index, inst)), function_id);
        block->end = pc;
        return AnalysisState::Branch;
    }
    case 0x949:   // BRX
    case 0x958: { // BRXU
        if (split) {
            throw NotImplementedException("Conditional Ampere indirect branch");
        }
        return AnalyzeAmpereBRX(block, function_id, pc);
    }
    case 0x944: { // CALL.REL
        const std::optional<IR::Condition> cond = FlowCondition(inst, split);
        if (!cond) {
            return AnalysisState::Continue;
        }
        const Location target = Ampere::LocationOf(RelativeTarget(index, inst));
        if (!IsLinkedCall(env, index)) {
            // A jump
            if (*cond != IR::Condition{true}) {
                block->cond = *cond;
                block->branch_false = AddLabel(block, block->stack, pc + 1, function_id);
            } else {
                block->cond = IR::Condition{true};
            }
            block->branch_true = AddLabel(block, block->stack, target, function_id);
            block->end = pc;
            return AnalysisState::Branch;
        }
        AnalyzeAmpereCall(block, function_id, pc, target, *cond);
        return AnalysisState::Branch;
    }
    case 0x950: { // RET.REL: back to the instruction after the call
        const std::optional<IR::Condition> cond = FlowCondition(inst, split);
        if (!cond) {
            return AnalysisState::Continue;
        }
        if (*cond != IR::Condition{true}) {
            block->cond = *cond;
            block->branch_false = AddLabel(block, block->stack, pc + 1, function_id);
        } else {
            block->cond = IR::Condition{true};
        }
        block->end_class = EndClass::Return;
        block->end = pc;
        return AnalysisState::Branch;
    }
    case 0x94d: { // EXIT
        const std::optional<IR::Condition> cond = FlowCondition(inst, split);
        if (!cond) {
            return AnalysisState::Continue;
        }
        if (exits_to_dispatcher) {
            if (function_id != 0) {
                throw NotImplementedException("Dispatch EXIT on external function");
            }
            block->end = pc;
            block->end_class = EndClass::Branch;
            block->cond = *cond;
            block->branch_true = dispatch_block;
            block->branch_false =
                *cond != IR::Condition{true} ? AddLabel(block, block->stack, pc + 1, function_id) : nullptr;
            return AnalysisState::Branch;
        }
        if (*cond != IR::Condition{true}) {
            AnalyzeCondInst(block, function_id, pc, EndClass::Exit, *cond);
            return AnalysisState::Branch;
        }
        block->end = pc + 1;
        block->end_class = EndClass::Exit;
        return AnalysisState::Branch;
    }
    case 0x95b: { // KILL
        const std::optional<IR::Condition> cond = FlowCondition(inst, split);
        if (!cond) {
            return AnalysisState::Continue;
        }
        AnalyzeCondInst(block, function_id, pc, EndClass::Kill, *cond);
        return AnalysisState::Branch;
    }
    case 0x95c: // BPT
        throw NotImplementedException("Ampere BPT");
    case 0x547: // BRA.U with a uniform predicate
        throw NotImplementedException("Ampere uniform BRA");
    default:
        break;
    }
    if (Ampere::IsNoOp(inst)) {
        return AnalysisState::Continue;
    }
    const Ampere::PredOperand guard = Ampere::Guard(inst);
    if (guard.IsAlways() || guard.IsNever()) {
        // An instruction that never runs is skipped by the translation
        return AnalysisState::Continue;
    }
    AnalyzeCondInst(block, function_id, pc, EndClass::Branch, guard.Condition());
    return AnalysisState::Branch;
}

Block* CFG::SplitAmpereGuard(Block* block, FunctionId function_id, Location pc, IR::Condition guard) {
    if (block->begin != pc) {
        // End the block before the instruction; it is analyzed again as a block of its own
        block->end = pc;
        block->cond = IR::Condition{true};
        block->branch_true = AddLabel(block, block->stack, pc, function_id);
        block->branch_false = nullptr;
        return nullptr;
    }
    // A virtual block tests the guard; the visited block, moved behind it, holds the instruction.
    // It goes in front of the virtual block AnalyzeCondInst may add for the instruction's own
    // condition.
    Block* const inner{block_pool.Create()};
    Block virtual_block{};
    virtual_block.begin = block->begin.OuterVirtual();
    virtual_block.end = block->begin.OuterVirtual();
    virtual_block.end_class = EndClass::Branch;
    virtual_block.stack = block->stack;
    virtual_block.cond = guard;
    virtual_block.branch_true = inner;
    virtual_block.branch_false = nullptr;
    *inner = std::move(*block);
    *block = std::move(virtual_block);
    block->branch_false = AddLabel(inner, block->stack, pc + 1, function_id);
    functions[function_id].blocks.insert(*inner);
    return inner;
}

void CFG::AnalyzeAmpereCall(Block* block, FunctionId function_id, Location pc, Location target,
                            IR::Condition cond) {
    const auto function_of = [&]() -> FunctionId {
        const auto it = std::ranges::find(functions, target, &Function::entrypoint);
        if (it != functions.end()) {
            return static_cast<FunctionId>(std::distance(functions.begin(), it));
        }
        functions.emplace_back(block_pool, target);
        return functions.size() - 1;
    };
    if (cond == IR::Condition{true}) {
        const FunctionId call_id = function_of();
        block->end_class = EndClass::Call;
        block->function_call = call_id;
        block->return_block = AddLabel(block, block->stack, pc + 1, function_id);
        block->end = pc;
        return;
    }
    if (block->begin != pc) {
        // Give the conditional call a block of its own, as AnalyzeCondInst does
        block->end = pc;
        block->cond = IR::Condition{true};
        block->branch_true = AddLabel(block, block->stack, pc, function_id);
        block->branch_false = nullptr;
        return;
    }
    const FunctionId call_id = function_of();
    Block* const call_block{block_pool.Create()};
    Block virtual_block{};
    virtual_block.begin = block->begin.Virtual();
    virtual_block.end = block->begin.Virtual();
    virtual_block.end_class = EndClass::Branch;
    virtual_block.stack = block->stack;
    virtual_block.cond = cond;
    virtual_block.branch_true = call_block;
    virtual_block.branch_false = nullptr;
    *call_block = std::move(*block);
    *block = std::move(virtual_block);
    call_block->end = pc;
    call_block->end_class = EndClass::Call;
    call_block->function_call = call_id;
    Block* const next = AddLabel(call_block, block->stack, pc + 1, function_id);
    call_block->return_block = next;
    block->branch_false = next;
    functions[function_id].blocks.insert(*call_block);
}

CFG::AnalysisState CFG::AnalyzeAmpereBRX(Block* block, FunctionId function_id, Location pc) {
    const uint32_t index = Ampere::InstructionIndex(pc);
    const Instruction inst = Ampere::ReadAmpereInstruction(env, index);
    const bool uniform = inst.Bits(0, 12) == 0x958;
    const std::optional<IR::Condition> cond = FlowCondition(inst);
    if (!cond) {
        return AnalysisState::Continue;
    }
    if (*cond != IR::Condition{true}) {
        throw NotImplementedException("Conditional Ampere indirect branch");
    }
    const uint32_t target_reg = inst.Bits(24, uniform ? 6 : 8);
    const std::optional<BranchTable> table =
        TrackBranchTable(env, index, target_reg, uniform);
    if (!table) {
        throw NotImplementedException("Failed to track Ampere indirect branch");
    }
    // The target is the register plus the address of the next instruction plus the offset
    const int64_t bias = static_cast<int64_t>(Ampere::CodeOffset(index + 1)) +
                         (Ampere::SignedBits64(inst, 32, 50) & ~int64_t{3});
    std::vector<uint32_t> targets;
    for (uint32_t i = 0; i < table->entries; ++i) {
        const uint32_t value = env.ReadCbufValue(table->bank, table->offset + i * 4);
        const int64_t target = static_cast<int64_t>(static_cast<int32_t>(value)) + bias;
        if (target < 0 || target % 16 != 0 || target >= MAX_PROGRAM_SIZE) {
            throw RuntimeError("Ampere indirect branch target {:#x} out of the program", target);
        }
        targets.push_back(static_cast<uint32_t>(target));
    }
    std::ranges::sort(targets);
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    block->indirect_branches.reserve(targets.size());
    for (const uint32_t target : targets) {
        Block* const branch{AddLabel(block, block->stack, Ampere::LocationOf(target / 16), function_id)};
        block->indirect_branches.push_back({
            .block = branch,
            .address = target,
        });
    }
    block->cond = IR::Condition{true};
    block->end = pc + 1;
    block->end_class = EndClass::IndirectBranch;
    block->branch_reg = Ampere::RegisterOf(target_reg, uniform);
    block->branch_offset = static_cast<int32_t>(bias);
    return AnalysisState::Branch;
}

} // namespace Shader::Maxwell::Flow
