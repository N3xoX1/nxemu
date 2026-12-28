// SPDX-License-Identifier: GPL-2.0-or-later

// Tessellation control shaders of NVN can store their outputs straight to the output buffer, which
// starts at address zero for the shader: DirectOutputWritePass turns the stores into attributes.

#include <array>
#include <cstdio>
#include <optional>
#include <utility>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};

namespace IR = Shader::IR;

namespace {
unsigned failures{};
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label);
    }
}

// Outputs of the program: the position and the generic attribute 1, in this order in the buffer.
class HeaderEnvironment final : public Shader::Environment {
public:
    explicit HeaderEnvironment(Shader::Stage stage_) {
        stage = stage_;
        sph.vtg.omap_systemb.raw = 0xF0;
        sph.vtg.omap_generic_vector[0] = 0xF0;
    }
    uint64_t ReadInstruction(uint32_t) override {
        return 0;
    }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(uint32_t) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(uint32_t) override {
        return false;
    }
    uint32_t ReadViewportTransformState() override {
        return 0;
    }
    uint32_t TextureBoundBuffer() const override {
        return 0;
    }
    uint32_t LocalMemorySize() const override {
        return 0;
    }
    uint32_t SharedMemorySize() const override {
        return 0;
    }
    std::array<uint32_t, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
        return std::nullopt;
    }
    void Dump(uint64_t, uint64_t) override {}
};

struct Fixture {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Program program{};

    explicit Fixture(Shader::Stage stage) {
        program.stage = stage;
    }
    IR::Block* AddBlock() {
        IR::Block* const block{block_pool.Create(inst_pool)};
        program.blocks.push_back(block);
        program.post_order_blocks.insert(program.post_order_blocks.begin(), block);
        program.syntax_list.push_back(
            {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
        return block;
    }
};

// base + lane * 4 + displacement, as the shaders compute it
IR::U64 LaneAddress(IR::IREmitter& ir, const IR::U32& base, uint32_t displacement) {
    const IR::U32 lane{ir.ShiftLeftLogical(ir.LaneId(), ir.Imm32(2))};
    const IR::U32 low{ir.IAdd(lane, base)};
    const IR::U64 address{ir.PackUint2x32(ir.CompositeConstruct(low, ir.Imm32(0)))};
    return displacement == 0 ? address : IR::U64{ir.IAdd(address, ir.Imm64(uint64_t{displacement}))};
}

struct Result {
    std::vector<std::pair<IR::Attribute, uint32_t>> attributes;
    size_t global_writes{};
};

Result Run(Fixture& fixture) {
    HeaderEnvironment env{fixture.program.stage};
    Shader::Optimization::DirectOutputWritePass(env, fixture.program);
    Result result;
    for (IR::Block* const block : fixture.program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::WriteGlobal32) {
                ++result.global_writes;
            } else if (inst.GetOpcode() == IR::Opcode::SetAttribute) {
                const IR::Value value{inst.Arg(1).Resolve()};
                result.attributes.emplace_back(
                    inst.Arg(0).Attribute(),
                    value.IsImmediate() ? 0 : value.InstRecursive()->Arg(0).U32());
            }
        }
    }
    return result;
}

// The first component of the buffer and its 12 bytes of patch attributes take 4 components of 32
// lanes: outputs start at 0x200, 0x80 bytes apart.
void StoreEveryOutput(IR::IREmitter& ir) {
    for (uint32_t component = 0; component < 8; ++component) {
        ir.WriteGlobal32(LaneAddress(ir, ir.Imm32(uint32_t{0x200}), component * 0x80),
                         ir.Imm32(100 + component));
    }
}
} // Anonymous namespace

int main() {
    {
        Fixture fixture{Shader::Stage::TessellationControl};
        IR::IREmitter ir{*fixture.AddBlock()};
        ir.WriteGlobal32(LaneAddress(ir, ir.Imm32(uint32_t{0x80}), 0), ir.Imm32(uint32_t{1}));
        StoreEveryOutput(ir);
        const Result result{Run(fixture)};
        Check(result.global_writes == 0, "no store to the output buffer is left");
        Check(result.attributes.size() == 8, "one attribute for each output, none for the header");
        for (uint32_t i = 0; i < result.attributes.size(); ++i) {
            const IR::Attribute expected{i < 4 ? IR::Attribute::PositionX + i
                                               : IR::Attribute::Generic1X + (i - 4)};
            Check(result.attributes[i] == std::pair(expected, 100 + i), "attribute and its value");
        }
    }
    {
        Fixture fixture{Shader::Stage::TessellationEval};
        IR::IREmitter ir{*fixture.AddBlock()};
        StoreEveryOutput(ir);
        const Result result{Run(fixture)};
        Check(result.global_writes == 8 && result.attributes.empty(), "other stages are untouched");
    }
    {
        // Addresses from a constant buffer, or past the outputs, are global memory
        Fixture fixture{Shader::Stage::TessellationControl};
        IR::IREmitter ir{*fixture.AddBlock()};
        const IR::Value buffer{ir.CompositeConstruct(ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x10)),
                                                     ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x14)))};
        ir.WriteGlobal32(ir.PackUint2x32(buffer), ir.Imm32(uint32_t{7}));
        const Result untouched{Run(fixture)};
        Check(untouched.global_writes == 1 && untouched.attributes.empty(),
              "a store to global memory stays");
        StoreEveryOutput(ir);
        const Result mixed{Run(fixture)};
        Check(mixed.global_writes == 1 && mixed.attributes.size() == 8,
              "a store to global memory stays next to outputs");
    }
    {
        // The base comes from a branch that never runs, or from the one that does
        Fixture fixture{Shader::Stage::TessellationControl};
        IR::Block* const entry{fixture.AddBlock()};
        IR::Block* const dead{fixture.AddBlock()};
        IR::Block* const merge{fixture.AddBlock()};
        entry->AddBranch(dead);
        entry->AddBranch(merge);
        dead->AddBranch(merge);
        IR::IREmitter dead_ir{*dead};
        const IR::U32 other_base{dead_ir.GetCbuf(dead_ir.Imm32(0), dead_ir.Imm32(0))};
        IR::IREmitter ir{*merge};
        IR::Inst& phi{*merge->PrependNewInst(merge->end(), IR::Opcode::Phi)};
        phi.SetFlags(IR::Type::U32);
        phi.AddPhiOperand(entry, IR::Value{uint32_t{0x200}});
        phi.AddPhiOperand(dead, other_base);
        ir.WriteGlobal32(LaneAddress(ir, IR::U32{IR::Value{&phi}}, 0), ir.Imm32(uint32_t{5}));
        fixture.program.syntax_list.push_back(
            {.data{.if_node{.cond = IR::U1{IR::Value{false}}, .body = dead, .merge = merge}},
             .type = IR::AbstractSyntaxNode::Type::If});
        const Result result{Run(fixture)};
        Check(result.global_writes == 0 && result.attributes.size() == 1 &&
                  result.attributes[0] == std::pair(IR::Attribute::PositionX, uint32_t{5}),
              "operands of dead branches are ignored");
    }
    std::printf("%s\n", failures == 0 ? "PASS" : "FAILED");
    return failures == 0 ? 0 : 1;
}
