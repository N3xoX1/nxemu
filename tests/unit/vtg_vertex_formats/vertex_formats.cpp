// SPDX-License-Identifier: GPL-2.0-or-later
// A vertex stage running as compute decodes its attributes itself. A pass drawing the same model
// without geometry shader leaves that to the host, so both have to give the same bits: one bit off
// on a skinning weight and the model fails the equal depth test of the second pass.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_shader_recompiler/vtg_as_compute.h"

namespace IR = Shader::IR;
namespace DrawInfo = Shader::VtgDrawInfo;
using Shader::VtgComponentType;

namespace {
/// Runs one invocation of a program made of a single block
class Invocation {
public:
    Invocation(std::map<uint32_t, std::vector<uint32_t>>& storage_, uint32_t index_)
        : storage{storage_}, index{index_} {}

    void Run(IR::Block& block) {
        for (IR::Inst& inst : block.Instructions()) {
            values[&inst] = Execute(inst);
        }
    }

private:
    uint32_t U(const IR::Value& value) {
        if (!value.IsImmediate()) {
            return values.at(value.InstRecursive());
        }
        switch (value.Type()) {
        case IR::Type::U1:
            return value.U1() ? 1 : 0;
        case IR::Type::F32:
            return std::bit_cast<uint32_t>(value.F32());
        default:
            return value.U32();
        }
    }

    float F(const IR::Value& value) {
        return std::bit_cast<float>(U(value));
    }

    uint32_t Execute(IR::Inst& inst) {
        const auto u{[&](size_t arg) { return U(inst.Arg(arg)); }};
        const auto f{[&](size_t arg) { return F(inst.Arg(arg)); }};
        const auto bits{[](float value) { return std::bit_cast<uint32_t>(value); }};
        switch (inst.GetOpcode()) {
        case IR::Opcode::Prologue:
        case IR::Opcode::Epilogue:
        case IR::Opcode::Void:
            return 0;
        case IR::Opcode::Identity:
        case IR::Opcode::BitCastU32F32:
        case IR::Opcode::BitCastF32U32:
            return u(0);
        case IR::Opcode::WorkgroupId:
            return index / Shader::VTG_LOCAL_SIZE;
        case IR::Opcode::LocalInvocationId:
            return index % Shader::VTG_LOCAL_SIZE;
        case IR::Opcode::CompositeExtractU32x3:
            // Only the identifiers above are vectors, and the dispatch has one dimension
            return u(1) == 0 ? u(0) : 0;
        case IR::Opcode::LoadStorage32: {
            const std::vector<uint32_t>& words{storage.at(u(0))};
            return u(1) / 4 < words.size() ? words[u(1) / 4] : 0;
        }
        case IR::Opcode::WriteStorage32:
            storage.at(u(0)).at(u(1) / 4) = u(2);
            return 0;
        case IR::Opcode::IAdd32:
            return u(0) + u(1);
        case IR::Opcode::ISub32:
            return u(0) - u(1);
        case IR::Opcode::IMul32:
            return u(0) * u(1);
        case IR::Opcode::UDiv32:
        case IR::Opcode::SDiv32:
            return u(0) / u(1);
        case IR::Opcode::UMin32:
            return std::min(u(0), u(1));
        case IR::Opcode::UMax32:
            return std::max(u(0), u(1));
        case IR::Opcode::BitwiseAnd32:
            return u(0) & u(1);
        case IR::Opcode::BitwiseOr32:
            return u(0) | u(1);
        case IR::Opcode::ShiftLeftLogical32:
            return u(0) << u(1);
        case IR::Opcode::ShiftRightLogical32:
            return u(0) >> u(1);
        case IR::Opcode::BitFieldUExtract:
            return (u(0) << (32 - u(1) - u(2))) >> (32 - u(2));
        case IR::Opcode::BitFieldSExtract:
            return static_cast<uint32_t>(static_cast<int32_t>(u(0) << (32 - u(1) - u(2))) >>
                                         (32 - u(2)));
        case IR::Opcode::ULessThan:
            return u(0) < u(1);
        case IR::Opcode::IEqual:
            return u(0) == u(1);
        case IR::Opcode::INotEqual:
            return u(0) != u(1);
        case IR::Opcode::SelectU32:
        case IR::Opcode::SelectF32:
            return u(0) != 0 ? u(1) : u(2);
        case IR::Opcode::ConvertF32U32:
            return bits(static_cast<float>(u(0)));
        case IR::Opcode::ConvertF32S32:
            return bits(static_cast<float>(static_cast<int32_t>(u(0))));
        case IR::Opcode::FPNeg32:
            return bits(-f(0));
        case IR::Opcode::FPMul32:
            return bits(f(0) * f(1));
        case IR::Opcode::FPFma32:
            return bits(std::fma(f(0), f(1), f(2)));
        case IR::Opcode::FPMax32:
            return bits(std::max(f(0), f(1)));
        default:
            throw std::logic_error("opcode the test does not run: " +
                                   std::string{IR::NameOf(inst.GetOpcode())});
        }
    }

    std::map<uint32_t, std::vector<uint32_t>>& storage;
    std::map<const IR::Inst*, uint32_t> values;
    uint32_t index;
};

/// Words the vertex stage writes for each vertex of a buffer holding one word per vertex, when it
/// copies the attribute to its position
std::vector<uint32_t> Decode(const Shader::VtgVertexAttribute& attribute,
                             const std::vector<uint32_t>& vertices, uint32_t& stride) {
    Shader::ObjectPool<IR::Inst> inst_pool{256};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* const block{block_pool.Create(inst_pool)};
    IR::Program program{};
    IR::IREmitter ir{*block};
    ir.Prologue();
    for (uint32_t component = 0; component < 4; ++component) {
        const IR::Attribute input{IR::Attribute::Generic0X + component};
        const IR::Attribute output{IR::Attribute::PositionX + component};
        ir.SetAttribute(output, ir.GetAttribute(input), ir.Imm32(0U));
        program.info.loads.Set(input);
        program.info.stores.Set(output);
    }
    ir.Epilogue();
    program.stage = Shader::Stage::VertexB;
    program.blocks.push_back(block);
    program.post_order_blocks.push_back(block);
    program.syntax_list.push_back(
        {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});

    Shader::VtgVertexInputs inputs{};
    inputs[0] = attribute;
    const Shader::VtgVaryingLayout layout{program.info.stores};
    Shader::VtgVertexBindings bindings;
    if (!Shader::Optimization::VtgVertexToCompute(inst_pool, block_pool, program, inputs, layout,
                                                  bindings)) {
        throw std::logic_error("the vertex stage was not converted");
    }
    stride = layout.stride;
    const uint32_t count{static_cast<uint32_t>(vertices.size())};
    std::map<uint32_t, std::vector<uint32_t>> storage;
    std::vector<uint32_t>& draw{storage[bindings.draw_info]};
    draw.resize(DrawInfo::NUM_WORDS);
    draw[DrawInfo::VERTEX_COUNT] = count;
    draw[DrawInfo::INSTANCE_COUNT] = 1;
    draw[DrawInfo::ATTRIBUTES + DrawInfo::ATTRIBUTE_STRIDE] = sizeof(uint32_t);
    storage[bindings.index_buffer];
    storage[bindings.output].resize(size_t{count} * stride);
    storage[bindings.vertex_buffers.at(0).second] = vertices;
    for (uint32_t vertex = 0; vertex < count; ++vertex) {
        Invocation{storage, vertex}.Run(*block);
    }
    return storage[bindings.output];
}

struct Field {
    uint32_t offset;
    uint32_t bits;
};

/// Decodes every value of every component, returns how many are not the exact quotient
size_t CountWrong(VtgComponentType type, bool packed, const std::vector<Field>& fields) {
    Shader::VtgVertexAttribute attribute{.type = type,
                                         .components = static_cast<uint8_t>(fields.size()),
                                         .bits = static_cast<uint8_t>(packed ? 0 : fields[0].bits)};
    uint32_t largest{};
    for (size_t index = 0; index < fields.size(); ++index) {
        largest = std::max(largest, fields[index].bits);
        if (packed) {
            attribute.packed_offsets[index] = static_cast<uint8_t>(fields[index].offset);
            attribute.packed_bits[index] = static_cast<uint8_t>(fields[index].bits);
        }
    }
    std::vector<uint32_t> vertices(size_t{1} << largest);
    const auto raw{[&](size_t vertex, size_t component) {
        // A different value in each component: one read in the place of another is seen
        const Field& field{fields[component]};
        return static_cast<uint32_t>(vertex + component * 37) & ((1U << field.bits) - 1);
    }};
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        for (size_t component = 0; component < fields.size(); ++component) {
            vertices[vertex] |= raw(vertex, component) << fields[component].offset;
        }
    }
    uint32_t stride{};
    const std::vector<uint32_t> output{Decode(attribute, vertices, stride)};
    size_t wrong{};
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        for (size_t component = 0; component < fields.size(); ++component) {
            const uint32_t bits{fields[component].bits};
            const uint32_t value{raw(vertex, component)};
            float expected{};
            if (type == VtgComponentType::UNorm) {
                expected = static_cast<float>(value) / static_cast<float>((1U << bits) - 1);
            } else {
                const int32_t sign{static_cast<int32_t>(value << (32 - bits)) >> (32 - bits)};
                expected = std::max(static_cast<float>(sign) /
                                        static_cast<float>((1U << (bits - 1)) - 1),
                                    -1.0f);
            }
            wrong += output[vertex * stride + component] != std::bit_cast<uint32_t>(expected);
        }
    }
    return wrong;
}
} // Anonymous namespace

int main() {
    const std::vector<Field> bytes{{0, 8}, {8, 8}, {16, 8}, {24, 8}};
    const std::vector<Field> shorts{{0, 16}, {16, 16}};
    const std::vector<Field> packed{{0, 10}, {10, 10}, {20, 10}, {30, 2}};
    unsigned failures{};
    const auto check{[&](const char* name, VtgComponentType type, bool is_packed,
                         const std::vector<Field>& fields) {
        if (const size_t wrong{CountWrong(type, is_packed, fields)}; wrong != 0) {
            ++failures;
            std::fprintf(stderr, "FAIL: %s: %zu values are not what the host fetches\n", name, wrong);
        }
    }};
    check("unorm 8", VtgComponentType::UNorm, false, bytes);
    check("snorm 8", VtgComponentType::SNorm, false, bytes);
    check("unorm 16", VtgComponentType::UNorm, false, shorts);
    check("snorm 16", VtgComponentType::SNorm, false, shorts);
    check("unorm 10 10 10 2", VtgComponentType::UNorm, true, packed);
    check("snorm 10 10 10 2", VtgComponentType::SNorm, true, packed);
    return failures == 0 ? 0 : 1;
}
