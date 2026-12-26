// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <optional>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/frontend/maxwell/direct_output.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {
/// Bytes between two components of the output buffer: one 32-bit value for each lane.
constexpr uint32_t COMPONENT_STRIDE{DirectOutput::LANES * 4};
/// The buffer starts with the tessellation levels and the attributes of the patch.
constexpr uint32_t FIRST_COMPONENT{1 + DirectOutput::HEADER_SIZE / 4};

using DeadBlocks = std::vector<const IR::Block*>;

/// Bodies of the conditions that constant propagation proved false.
DeadBlocks CollectDeadBlocks(const IR::Program& program) {
    DeadBlocks dead;
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        if (node.type != IR::AbstractSyntaxNode::Type::If) {
            continue;
        }
        IR::Value cond{node.data.if_node.cond};
        if (!cond.IsImmediate() && cond.InstRecursive()->GetOpcode() == IR::Opcode::ConditionRef) {
            cond = cond.InstRecursive()->Arg(0).Resolve();
        }
        if (cond.IsImmediate() && !cond.U1()) {
            dead.push_back(node.data.if_node.body);
        }
    }
    return dead;
}

/// Evaluates an address relative to the lane's own value in a component.
std::optional<uint32_t> Evaluate(const DeadBlocks& dead, const IR::Value& unresolved, uint32_t depth = 0) {
    if (depth > 32) {
        return std::nullopt;
    }
    const IR::Value value{unresolved.Resolve()};
    if (value.IsImmediate()) {
        return value.U32();
    }
    const IR::Inst* const inst{value.InstRecursive()};
    switch (inst->GetOpcode()) {
    case IR::Opcode::ShiftLeftLogical32: {
        const IR::Value base{inst->Arg(0).Resolve()};
        const IR::Value shift{inst->Arg(1).Resolve()};
        const bool is_lane_offset{!base.IsImmediate() &&
                                  base.InstRecursive()->GetOpcode() == IR::Opcode::LaneId &&
                                  shift.IsImmediate() && shift.U32() == 2};
        return is_lane_offset ? std::optional{0U} : std::nullopt;
    }
    case IR::Opcode::IAdd32: {
        const std::optional<uint32_t> lhs{Evaluate(dead, inst->Arg(0), depth + 1)};
        const std::optional<uint32_t> rhs{lhs ? Evaluate(dead, inst->Arg(1), depth + 1) : std::nullopt};
        return rhs ? std::optional{*lhs + *rhs} : std::nullopt;
    }
    case IR::Opcode::Phi: {
        std::optional<uint32_t> result;
        for (size_t i = 0; i < inst->NumArgs(); ++i) {
            if (std::ranges::find(dead, inst->PhiBlock(i)) != dead.end()) {
                continue;
            }
            const std::optional<uint32_t> operand{Evaluate(dead, inst->Arg(i), depth + 1)};
            if (!operand || (result && *result != *operand)) {
                return std::nullopt;
            }
            result = operand;
        }
        return result;
    }
    default:
        return std::nullopt;
    }
}

struct DirectWrite {
    IR::Block* block;
    IR::Inst* inst;
    std::optional<uint32_t> offset;
};

/// Returns the write when its address is in the output buffer, which starts at address zero.
std::optional<DirectWrite> FindDirectWrite(const DeadBlocks& dead, IR::Block* block,
                                           IR::Inst& inst) {
    if (inst.GetOpcode() != IR::Opcode::WriteGlobal32) {
        return std::nullopt;
    }
    uint32_t offset{};
    IR::Value address{inst.Arg(0).Resolve()};
    if (!address.IsImmediate() && address.InstRecursive()->GetOpcode() == IR::Opcode::IAdd64) {
        const IR::Inst* const add{address.InstRecursive()};
        const IR::Value rhs{add->Arg(1).Resolve()};
        if (!rhs.IsImmediate()) {
            return std::nullopt;
        }
        offset = static_cast<uint32_t>(rhs.U64());
        address = add->Arg(0).Resolve();
    }
    if (address.IsImmediate() ||
        address.InstRecursive()->GetOpcode() != IR::Opcode::PackUint2x32) {
        return std::nullopt;
    }
    const IR::Value vector{address.InstRecursive()->Arg(0).Resolve()};
    if (vector.IsImmediate() ||
        vector.InstRecursive()->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
        return std::nullopt;
    }
    const std::optional<uint32_t> high{Evaluate(dead, vector.InstRecursive()->Arg(1))};
    if (!high || *high != 0) {
        return std::nullopt;
    }
    const std::optional<uint32_t> low{Evaluate(dead, vector.InstRecursive()->Arg(0))};
    return DirectWrite{block, &inst, low ? std::optional{*low + offset} : std::nullopt};
}

/// The buffer holds the enabled outputs of the program header, without gaps.
boost::container::small_vector<IR::Attribute, 32> OutputComponents(const ProgramHeader& sph) {
    boost::container::small_vector<IR::Attribute, 32> components;
    for (uint32_t bit = 0; bit < 8; ++bit) {
        if (((sph.vtg.omap_systemb.raw >> bit) & 1) != 0) {
            components.push_back(IR::Attribute::PrimitiveId + bit);
        }
    }
    for (uint32_t index = 0; index < 32; ++index) {
        const std::array<bool, 4> mask{sph.vtg.OutputGeneric(index)};
        for (uint32_t element = 0; element < 4; ++element) {
            if (mask[element]) {
                components.push_back(IR::Attribute::Generic0X + (index * 4 + element));
            }
        }
    }
    return components;
}
} // Anonymous namespace

void DirectOutputWritePass(Environment& env, IR::Program& program) {
    if (program.stage != Stage::TessellationControl) {
        return;
    }
    const DeadBlocks dead{CollectDeadBlocks(program)};
    const boost::container::small_vector<IR::Attribute, 32> components{
        OutputComponents(env.SPH())};
    const auto find_attribute = [&](const DirectWrite& write) -> std::optional<IR::Attribute> {
        const uint32_t component{write.offset.value_or(0) / COMPONENT_STRIDE - FIRST_COMPONENT};
        if (!write.offset || *write.offset % COMPONENT_STRIDE != 0 ||
            component >= components.size()) {
            return std::nullopt;
        }
        return components[component];
    };
    boost::container::small_vector<DirectWrite, 32> writes;
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (const std::optional<DirectWrite> write{FindDirectWrite(dead, block, inst)}) {
                writes.push_back(*write);
            }
        }
    }
    if (std::ranges::none_of(writes, [&](const DirectWrite& write) {
            return find_attribute(write).has_value();
        })) {
        return;
    }
    for (const DirectWrite& write : writes) {
        if (const std::optional<IR::Attribute> attribute{find_attribute(write)}) {
            IR::IREmitter ir{*write.block, IR::Block::InstructionList::s_iterator_to(*write.inst)};
            const IR::F32 value{ir.BitCast<IR::F32>(IR::U32{write.inst->Arg(1)})};
            ir.SetAttribute(*attribute, value, ir.Imm32(0));
        }
        // Patch outputs are also written with AST: their copy is not needed
        write.inst->Invalidate();
    }
    program.InvalidateIR();
}

} // namespace Shader::Optimization
