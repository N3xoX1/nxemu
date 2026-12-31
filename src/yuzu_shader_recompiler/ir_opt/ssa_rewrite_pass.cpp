// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// This file implements the SSA rewriting algorithm proposed in
//
//      Simple and Efficient Construction of Static Single Assignment Form.
//      Braun M., Buchwald S., Hack S., Leiba R., Mallon C., Zwinkau A. (2013)
//      In: Jhala R., De Bosschere K. (eds)
//      Compiler Construction. CC 2013.
//      Lecture Notes in Computer Science, vol 7791.
//      Springer, Berlin, Heidelberg
//
//      https://link.springer.com/chapter/10.1007/978-3-642-37051-9_6
//

#include <algorithm>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/unordered/unordered_flat_map.hpp>

#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/opcodes.h"
#include "yuzu_shader_recompiler/frontend/ir/pred.h"
#include "yuzu_shader_recompiler/frontend/ir/reg.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {

enum class Status : uint8_t {
    Start,
    SetValue,
    PreparePhiArgument,
    PushPhiArgument,
};

struct ReadState {
    explicit ReadState(IR::Block* block_) : block{block_} {}
    ReadState() = default;

    IR::Block* block{};
    IR::Value result{};
    /// Phi of a sealed block with several predecessors, null while it is only pending
    IR::Inst* phi{};
    IR::Block* const* pred_it{};
    IR::Block* const* pred_end{};
    /// Operands of a pending phi, in Workspace::pending_operands
    size_t operands_begin{};
    size_t num_operands{};
    Status pc{Status::Start};
};

// Variable slots. Incomplete phis are completed in this order, which decides the order of the phis
// they create.
//   [0 .. num_regs)                 : registers
//   [num_regs + 0 .. num_regs + 14] : predicates P0..P6, (PT, unused), UP0..UP6
//   num_regs + 15                   : ZeroFlag
//   num_regs + 16                   : SignFlag
//   num_regs + 17                   : CarryFlag
//   num_regs + 18                   : OverflowFlag
//   [num_regs + 19 .. num_slots-1)  : GotoVariables, in increasing id
//   num_slots - 1                   : IndirectBranchVariable
constexpr uint32_t kDenseNonRegSlots = static_cast<uint32_t>(IR::NUM_PRED_SLOTS) + 4u;

struct IncompletePhiEntry {
    uint32_t slot;
    IR::Inst* phi;
};

struct SsaWorkspace {
    std::vector<IR::Block*> indexed_blocks;
    /// Definitions of registers, predicates and flags: one row of slots per block. Only grows, and
    /// is cleared by the next program that uses it.
    std::vector<IR::Value> dense_defs;
    /// Definitions of the other variables. A program can have hundreds of goto variables, each
    /// defined in few of its blocks.
    boost::unordered_flat_map<uint64_t, IR::Value> sparse_defs;
    /// Set once every reachable predecessor is visited: its definitions are final
    std::vector<uint8_t> sealed;
    /// Reachable predecessors left to visit
    std::vector<uint32_t> unvisited_predecessors;
    std::vector<boost::container::small_vector<IncompletePhiEntry, 4>> incomplete_phis;
    std::vector<ReadState> read_stack;
    std::vector<std::pair<IR::Block*, IR::Value>> pending_operands;
    boost::container::small_vector<uint32_t, 8> goto_ids;

    void TrimOversized() {
        constexpr size_t kMaxRetainedDefs = 65536; // 1 MiB
        constexpr size_t kMaxRetainedSparseDefs = 32768;
        constexpr size_t kMaxRetainedBlocks = 1024;
        if (dense_defs.capacity() > kMaxRetainedDefs) {
            std::vector<IR::Value>{}.swap(dense_defs);
        }
        if (sparse_defs.bucket_count() > kMaxRetainedSparseDefs) {
            boost::unordered_flat_map<uint64_t, IR::Value>{}.swap(sparse_defs);
        } else {
            sparse_defs.clear();
        }
        if (indexed_blocks.capacity() > kMaxRetainedBlocks) {
            std::vector<IR::Block*>{}.swap(indexed_blocks);
            std::vector<uint8_t>{}.swap(sealed);
            std::vector<uint32_t>{}.swap(unvisited_predecessors);
            std::vector<boost::container::small_vector<IncompletePhiEntry, 4>>{}.swap(
                incomplete_phis);
        } else {
            indexed_blocks.clear();
            sealed.clear();
            unvisited_predecessors.clear();
            for (boost::container::small_vector<IncompletePhiEntry, 4>& vec : incomplete_phis) {
                vec.clear();
            }
            incomplete_phis.clear();
        }
        if (read_stack.capacity() > kMaxRetainedBlocks) {
            std::vector<ReadState>{}.swap(read_stack);
        } else {
            read_stack.clear();
        }
        if (pending_operands.capacity() > kMaxRetainedBlocks) {
            std::vector<std::pair<IR::Block*, IR::Value>>{}.swap(pending_operands);
        } else {
            pending_operands.clear();
        }
        goto_ids.clear();
    }
};

class Pass {
public:
    Pass(SsaWorkspace& ws_, uint32_t num_blocks_, uint32_t num_regs_, uint32_t num_gotos_)
        : ws{ws_}, num_blocks{num_blocks_}, num_regs{num_regs_},
          num_dense_slots{num_regs_ + kDenseNonRegSlots},
          num_slots{num_regs_ + kDenseNonRegSlots + num_gotos_ + 1u} {
        const size_t total_defs{static_cast<size_t>(num_blocks) *
                                static_cast<size_t>(num_dense_slots)};
        const size_t reused_defs{std::min(total_defs, ws.dense_defs.size())};
        if (reused_defs > 0) {
            std::memset(ws.dense_defs.data(), 0, reused_defs * sizeof(IR::Value));
        }
        if (total_defs > ws.dense_defs.size()) {
            ws.dense_defs.resize(total_defs);
        }
        ws.sealed.assign(num_blocks, 0);
        ws.incomplete_phis.resize(num_blocks);
        for (boost::container::small_vector<IncompletePhiEntry, 4>& vec : ws.incomplete_phis) {
            vec.clear();
        }
    }

    [[nodiscard]] uint32_t RegSlot(IR::Reg reg) const noexcept {
        return static_cast<uint32_t>(IR::RegIndex(reg));
    }
    [[nodiscard]] uint32_t PredSlot(IR::Pred pred) const noexcept {
        return num_regs + static_cast<uint32_t>(IR::PredIndex(pred));
    }
    [[nodiscard]] uint32_t ZeroFlagSlot() const noexcept {
        return num_regs + static_cast<uint32_t>(IR::NUM_PRED_SLOTS) + 0u;
    }
    [[nodiscard]] uint32_t SignFlagSlot() const noexcept {
        return num_regs + static_cast<uint32_t>(IR::NUM_PRED_SLOTS) + 1u;
    }
    [[nodiscard]] uint32_t CarryFlagSlot() const noexcept {
        return num_regs + static_cast<uint32_t>(IR::NUM_PRED_SLOTS) + 2u;
    }
    [[nodiscard]] uint32_t OverflowFlagSlot() const noexcept {
        return num_regs + static_cast<uint32_t>(IR::NUM_PRED_SLOTS) + 3u;
    }
    [[nodiscard]] uint32_t IndirectBranchSlot() const noexcept {
        return num_slots - 1u;
    }
    [[nodiscard]] uint32_t GotoSlot(uint32_t goto_id) const noexcept {
        const boost::container::small_vector<uint32_t, 8>::const_iterator it{
            std::lower_bound(ws.goto_ids.begin(), ws.goto_ids.end(), goto_id)};
        return num_dense_slots + static_cast<uint32_t>(it - ws.goto_ids.begin());
    }

    [[nodiscard]] IR::Opcode UndefOpcodeForSlot(uint32_t slot) const noexcept {
        if (slot < num_regs || slot == IndirectBranchSlot()) {
            return IR::Opcode::UndefU32;
        }
        return IR::Opcode::UndefU1;
    }

    [[nodiscard]] static uint64_t SparseKey(uint32_t slot, const IR::Block* block) noexcept {
        return (uint64_t{block->DenseIndex()} << 32) | slot;
    }

    void WriteSlot(uint32_t slot, IR::Block* block, const IR::Value& value) {
        if (slot < num_dense_slots) {
            ws.dense_defs[static_cast<size_t>(block->DenseIndex()) * num_dense_slots + slot] = value;
        } else {
            ws.sparse_defs.insert_or_assign(SparseKey(slot, block), value);
        }
    }

    [[nodiscard]] IR::Value DefSlot(uint32_t slot, const IR::Block* block) const noexcept {
        if (slot < num_dense_slots) {
            return ws.dense_defs[static_cast<size_t>(block->DenseIndex()) * num_dense_slots + slot];
        }
        const boost::unordered_flat_map<uint64_t, IR::Value>::const_iterator it{
            ws.sparse_defs.find(SparseKey(slot, block))};
        return it != ws.sparse_defs.end() ? it->second : IR::Value{};
    }

    IR::Value ReadSlot(uint32_t slot, IR::Block* root_block) {
        std::vector<ReadState>& stack{ws.read_stack};
        stack.clear();
        stack.emplace_back(nullptr);
        stack.emplace_back(root_block);
        const IR::Opcode undef_opcode{UndefOpcodeForSlot(slot)};
        const auto prepare_phi_operand = [&] {
            ReadState& state{stack.back()};
            if (state.pred_it == state.pred_end) {
                IR::Block* const block{state.block};
                const IR::Value result{state.phi
                                           ? TryRemoveTrivialPhi(*state.phi, block, undef_opcode)
                                           : ResolvePendingPhi(state, undef_opcode)};
                ws.pending_operands.resize(state.operands_begin);
                stack.pop_back();
                stack.back().result = result;
                WriteSlot(slot, block, result);
            } else {
                IR::Block* const imm_pred{*state.pred_it};
                state.pc = Status::PushPhiArgument;
                stack.emplace_back(imm_pred);
            }
        };
        do {
            IR::Block* const block{stack.back().block};
            switch (stack.back().pc) {
            case Status::Start: {
                if (IR::Value def{DefSlot(slot, block)}; !def.IsEmpty()) {
                    if (def == pending_phi) {
                        def = IR::Value{MaterializePhi(PendingFrame(block), undef_opcode)};
                        WriteSlot(slot, block, def);
                    }
                    stack.back().result = def;
                } else if (!ws.sealed[block->DenseIndex()]) {
                    IR::Inst* const phi{&*block->PrependNewInst(block->begin(), IR::Opcode::Phi)};
                    phi->SetFlags(IR::TypeOf(undef_opcode));

                    boost::container::small_vector<IncompletePhiEntry, 4>& list{
                        ws.incomplete_phis[block->DenseIndex()]};
                    bool updated{false};
                    for (IncompletePhiEntry& entry : list) {
                        if (entry.slot == slot) {
                            entry.phi = phi;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) {
                        list.push_back({slot, phi});
                    }
                    stack.back().result = IR::Value{phi};
                } else if (const std::span<IR::Block* const> imm_preds{block->ImmPredecessors()};
                           imm_preds.size() == 1) {
                    stack.back().pc = Status::SetValue;
                    stack.emplace_back(imm_preds.front());
                    break;
                } else {
                    WriteSlot(slot, block, pending_phi);

                    stack.back().phi = nullptr;
                    stack.back().operands_begin = ws.pending_operands.size();
                    stack.back().num_operands = 0;
                    stack.back().pred_it = imm_preds.data();
                    stack.back().pred_end = imm_preds.data() + imm_preds.size();
                    prepare_phi_operand();
                    break;
                }
            }
                [[fallthrough]];
            case Status::SetValue: {
                const IR::Value result{stack.back().result};
                WriteSlot(slot, block, result);
                stack.pop_back();
                stack.back().result = result;
                break;
            }
            case Status::PushPhiArgument: {
                ReadState& state{stack.back()};
                if (state.phi) {
                    state.phi->AddPhiOperand(*state.pred_it, state.result);
                } else {
                    ws.pending_operands.emplace_back(*state.pred_it, state.result);
                    ++state.num_operands;
                }
                ++state.pred_it;
            }
                [[fallthrough]];
            case Status::PreparePhiArgument:
                prepare_phi_operand();
                break;
            }
        } while (stack.size() > 1);
        return stack.back().result;
    }

    /// Counts the predecessors each reachable block waits for. They are the first num_reachable
    /// blocks: the others are never visited, so nothing waits for them.
    void PrepareSealing(uint32_t num_reachable) {
        ws.unvisited_predecessors.assign(num_reachable, 0);
        for (uint32_t index = 0; index < num_reachable; ++index) {
            for (const IR::Block* const pred : ws.indexed_blocks[index]->ImmPredecessors()) {
                ws.unvisited_predecessors[index] += pred->DenseIndex() < num_reachable ? 1u : 0u;
            }
            ws.sealed[index] = ws.unvisited_predecessors[index] == 0 ? 1 : 0;
        }
    }

    /// The definitions of a block are final once it is visited: seals the successors that were
    /// only waiting for it. A loop header has to wait for the end of its loop, whose definitions
    /// would be read too early otherwise.
    void FinishBlock(const IR::Block* block) {
        for (IR::Block* const successor : block->ImmSuccessors()) {
            if (--ws.unvisited_predecessors[successor->DenseIndex()] == 0) {
                SealBlock(successor);
            }
        }
    }

private:
    void SealBlock(IR::Block* block) {
        const uint32_t bidx{block->DenseIndex()};
        boost::container::small_vector<IncompletePhiEntry, 4>& list{ws.incomplete_phis[bidx]};
        if (!list.empty()) {
            std::sort(list.begin(), list.end(),
                      [](const IncompletePhiEntry& a, const IncompletePhiEntry& b) {
                          return a.slot < b.slot;
                      });
            for (const IncompletePhiEntry& entry : list) {
                AddPhiOperands(entry.slot, *entry.phi, block);
            }
        }
        ws.sealed[bidx] = 1;
    }

    ReadState& PendingFrame(IR::Block* block) {
        for (std::vector<ReadState>::reverse_iterator it = ws.read_stack.rbegin();
             it != ws.read_stack.rend(); ++it) {
            if (it->block == block && it->pc == Status::PushPhiArgument && !it->phi) {
                return *it;
            }
        }
        throw LogicError("Pending phi without a frame");
    }

    IR::Inst* MaterializePhi(ReadState& state, IR::Opcode undef_opcode) {
        IR::Block* const block{state.block};
        IR::Inst* const phi{&*block->PrependNewInst(block->begin(), IR::Opcode::Phi)};
        phi->SetFlags(IR::TypeOf(undef_opcode));
        for (size_t i = 0; i < state.num_operands; ++i) {
            const auto& [pred, value]{ws.pending_operands[state.operands_begin + i]};
            phi->AddPhiOperand(pred, value);
        }
        state.phi = phi;
        return phi;
    }

    IR::Value ResolvePendingPhi(ReadState& state, IR::Opcode undef_opcode) {
        IR::Value same;
        for (size_t i = 0; i < state.num_operands; ++i) {
            const IR::Value& op{ws.pending_operands[state.operands_begin + i].second};
            if (op.Resolve() == same.Resolve()) {
                continue;
            }
            if (!same.IsEmpty()) {
                return IR::Value{MaterializePhi(state, undef_opcode)};
            }
            same = op;
        }
        if (same.IsEmpty()) {
            IR::Block* const block{state.block};
            const IR::Block::iterator insert_point{
                std::ranges::find_if_not(block->Instructions(), IR::IsPhi)};
            same = IR::Value{&*block->PrependNewInst(insert_point, undef_opcode)};
        }
        return same;
    }

    IR::Value AddPhiOperands(uint32_t slot, IR::Inst& phi, IR::Block* block) {
        for (IR::Block* const imm_pred : block->ImmPredecessors()) {
            phi.AddPhiOperand(imm_pred, ReadSlot(slot, imm_pred));
        }
        return TryRemoveTrivialPhi(phi, block, UndefOpcodeForSlot(slot));
    }

    IR::Value TryRemoveTrivialPhi(IR::Inst& phi, IR::Block* block, IR::Opcode undef_opcode) {
        IR::Value same;
        const size_t num_args{phi.NumArgs()};
        for (size_t arg_index = 0; arg_index < num_args; ++arg_index) {
            const IR::Value& op{phi.Arg(arg_index)};
            if (op.Resolve() == same.Resolve() || op.Resolve() == IR::Value{&phi}) {
                continue;
            }
            if (!same.IsEmpty()) {
                return IR::Value{&phi};
            }
            same = op;
        }
        IR::Block::InstructionList& list{block->Instructions()};
        list.erase(IR::Block::InstructionList::s_iterator_to(phi));

        IR::Block::iterator reinsert_point{std::ranges::find_if_not(list, IR::IsPhi)};
        if (same.IsEmpty()) {
            reinsert_point = block->PrependNewInst(reinsert_point, undef_opcode);
            same = IR::Value{&*reinsert_point};
            ++reinsert_point;
        }
        list.insert(reinsert_point, phi);
        phi.ReplaceUsesWith(same);
        return same;
    }

    SsaWorkspace& ws;
    uint32_t num_blocks{};
    uint32_t num_regs{};
    uint32_t num_dense_slots{};
    uint32_t num_slots{};
    IR::Inst pending_phi_inst{IR::Opcode::Void, 0};
    const IR::Value pending_phi{&pending_phi_inst};
};

void VisitInst(Pass& pass, IR::Block* block, IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::SetRegister:
        if (const IR::Reg reg{inst.Arg(0).Reg()}; reg != IR::Reg::RZ) {
            pass.WriteSlot(pass.RegSlot(reg), block, inst.Arg(1));
        }
        break;
    case IR::Opcode::SetPred:
        if (const IR::Pred pred{inst.Arg(0).Pred()}; !IR::IsTruePred(pred)) {
            pass.WriteSlot(pass.PredSlot(pred), block, inst.Arg(1));
        }
        break;
    case IR::Opcode::SetGotoVariable:
        pass.WriteSlot(pass.GotoSlot(inst.Arg(0).U32()), block, inst.Arg(1));
        break;
    case IR::Opcode::SetIndirectBranchVariable:
        pass.WriteSlot(pass.IndirectBranchSlot(), block, inst.Arg(0));
        break;
    case IR::Opcode::SetZFlag:
        pass.WriteSlot(pass.ZeroFlagSlot(), block, inst.Arg(0));
        break;
    case IR::Opcode::SetSFlag:
        pass.WriteSlot(pass.SignFlagSlot(), block, inst.Arg(0));
        break;
    case IR::Opcode::SetCFlag:
        pass.WriteSlot(pass.CarryFlagSlot(), block, inst.Arg(0));
        break;
    case IR::Opcode::SetOFlag:
        pass.WriteSlot(pass.OverflowFlagSlot(), block, inst.Arg(0));
        break;
    case IR::Opcode::GetRegister:
        if (const IR::Reg reg{inst.Arg(0).Reg()}; reg != IR::Reg::RZ) {
            inst.ReplaceUsesWith(pass.ReadSlot(pass.RegSlot(reg), block));
        }
        break;
    case IR::Opcode::GetPred:
        if (const IR::Pred pred{inst.Arg(0).Pred()}; !IR::IsTruePred(pred)) {
            inst.ReplaceUsesWith(pass.ReadSlot(pass.PredSlot(pred), block));

        }
        break;
    case IR::Opcode::GetGotoVariable:
        inst.ReplaceUsesWith(pass.ReadSlot(pass.GotoSlot(inst.Arg(0).U32()), block));
        break;
    case IR::Opcode::GetIndirectBranchVariable:
        inst.ReplaceUsesWith(pass.ReadSlot(pass.IndirectBranchSlot(), block));
        break;
    case IR::Opcode::GetZFlag:
        inst.ReplaceUsesWith(pass.ReadSlot(pass.ZeroFlagSlot(), block));
        break;
    case IR::Opcode::GetSFlag:
        inst.ReplaceUsesWith(pass.ReadSlot(pass.SignFlagSlot(), block));
        break;
    case IR::Opcode::GetCFlag:
        inst.ReplaceUsesWith(pass.ReadSlot(pass.CarryFlagSlot(), block));
        break;
    case IR::Opcode::GetOFlag:
        inst.ReplaceUsesWith(pass.ReadSlot(pass.OverflowFlagSlot(), block));
        break;
    default:
        break;
    }
}

void VisitBlock(Pass& pass, IR::Block* block) {
    for (IR::Inst& inst : block->Instructions()) {
        VisitInst(pass, block, inst);
    }
    pass.FinishBlock(block);
}

IR::Type GetConcreteType(IR::Inst* inst) {
    boost::container::small_vector<IR::Inst*, 16> queue;
    queue.push_back(inst);
    size_t head{0};
    while (head < queue.size()) {
        IR::Inst* const current{queue[head++]};
        const size_t num_args{current->NumArgs()};
        for (size_t i = 0; i < num_args; ++i) {
            const IR::Type set_type{current->Arg(i).Type()};
            if (set_type != IR::Type::Opaque) {
                return set_type;
            }
            if (!current->Arg(i).IsImmediate()) {
                queue.push_back(current->Arg(i).Inst());
            }
        }
    }
    return IR::Type::Opaque;
}
} // Anonymous namespace

void SsaRewritePass(IR::Program& program) {
    if (program.post_order_blocks.empty()) {
        return;
    }
    thread_local SsaWorkspace ws;
    struct WorkspaceTrimGuard {
        SsaWorkspace& ref;
        ~WorkspaceTrimGuard() {
            ref.TrimOversized();
        }
    } trim_guard{ws};

    ws.indexed_blocks.clear();
    ws.goto_ids.clear();

    const auto register_block = [&](IR::Block* block) {
        const uint32_t idx{block->DenseIndex()};
        if (idx < ws.indexed_blocks.size() && ws.indexed_blocks[idx] == block) {
            return;
        }
        block->SetDenseIndex(static_cast<uint32_t>(ws.indexed_blocks.size()));
        ws.indexed_blocks.push_back(block);
    };

    uint32_t max_reg{0};
    const IR::BlockList::reverse_iterator rbegin{program.post_order_blocks.rbegin()};
    const IR::BlockList::reverse_iterator rend{program.post_order_blocks.rend()};
    for (IR::BlockList::reverse_iterator it = rbegin; it != rend; ++it) {
        register_block(*it);
    }
    const uint32_t num_reachable{static_cast<uint32_t>(ws.indexed_blocks.size())};
    for (IR::BlockList::reverse_iterator it = rbegin; it != rend; ++it) {
        IR::Block* const block{*it};
        for (IR::Block* const pred : block->ImmPredecessors()) {
            register_block(pred);
        }
        for (const IR::Inst& inst : block->Instructions()) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::SetRegister:
            case IR::Opcode::GetRegister:
                if (const IR::Reg reg{inst.Arg(0).Reg()}; reg != IR::Reg::RZ) {
                    max_reg = std::max(max_reg, static_cast<uint32_t>(IR::RegIndex(reg)) + 1u);
                }
                break;
            case IR::Opcode::SetGotoVariable:
            case IR::Opcode::GetGotoVariable: {
                ws.goto_ids.push_back(inst.Arg(0).U32());
                break;
            }
            default:
                break;
            }
        }
    }

    std::sort(ws.goto_ids.begin(), ws.goto_ids.end());
    ws.goto_ids.erase(std::unique(ws.goto_ids.begin(), ws.goto_ids.end()), ws.goto_ids.end());

    Pass pass{ws, static_cast<uint32_t>(ws.indexed_blocks.size()), max_reg,
              static_cast<uint32_t>(ws.goto_ids.size())};
    pass.PrepareSealing(num_reachable);
    for (IR::BlockList::reverse_iterator block = rbegin; block != rend; ++block) {
        VisitBlock(pass, *block);
    }
    for (IR::BlockList::reverse_iterator block = rbegin; block != rend; ++block) {
        for (IR::Inst& inst : (*block)->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::Phi) {
                if (inst.Type() == IR::Type::Opaque) {
                    inst.SetFlags(GetConcreteType(&inst));
                }
                inst.OrderPhiArgs();
            }
        }
    }
    // Trivial phis and replaced reads stay in their blocks as Identity instructions, often more
    // of them than real instructions. Those without uses cannot gain any now that the definition
    // tables are gone: drop them here, as dead code elimination would later (same order), instead
    // of letting every pass until then walk them.
    for (IR::Block* const block : program.post_order_blocks) {
        IR::Block::iterator it{block->end()};
        while (it != block->begin()) {
            --it;
            if (it->GetOpcode() == IR::Opcode::Identity && !it->HasUses()) {
                it->Invalidate();
                it = block->Instructions().erase(it);
            }
        }
    }
}

} // namespace Shader::Optimization
