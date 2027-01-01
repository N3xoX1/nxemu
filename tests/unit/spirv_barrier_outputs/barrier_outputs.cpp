// SPDX-License-Identifier: GPL-2.0-or-later

// Barriers and indexed attribute stores through the production SPIR-V backend:
// - BAR and MEMBAR.CTA use the Workgroup memory scope only where Vulkan allows it without the
//   Vulkan memory model: compute programs. A tessellation control BAR orders its outputs with
//   the Invocation memory scope and no semantics, as glslang emits barrier(); MEMBAR.CTA in a
//   graphics stage orders at the Device scope.
// - A program that stores attributes by index keeps the attributes it also stores directly as
//   outputs, even when the header's output map leaves them out, and the indexed store function
//   only switches over the outputs the map lists.
// - A program can read the tessellation levels.
// If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it. An optional argument
// runs only the section of that name.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/backend/spirv/spirv_emit_context.h"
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
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

class HeaderEnvironment final : public Shader::Environment {
public:
    explicit HeaderEnvironment(Shader::Stage program_stage) {
        stage = program_stage;
    }
    Shader::ProgramHeader& Header() {
        return sph;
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

struct Module {
    std::vector<uint32_t> words;
    std::map<uint32_t, uint32_t> constants; // id -> 32-bit value
};

void Validate(const std::vector<uint32_t>& words, const std::string& name) {
    const char* const validator{std::getenv("NXEMU_SPIRV_VAL")};
    if (!validator) {
        return;
    }
    const std::string path{"barrier_outputs_" + name + ".spv"};
    {
        std::ofstream file{path, std::ios::binary};
        file.write(reinterpret_cast<const char*>(words.data()),
                   static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    }
    const std::string command{std::string{"\""} + validator + "\" --target-env vulkan1.1 " + path};
    Check(std::system(command.c_str()) == 0, name + " passes spirv-val");
}

Module Emit(IR::Program& program, const std::string& name) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.max_user_clip_distances = 8;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    Module module;
    module.words = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    for (size_t i = 5; i < module.words.size();) {
        const uint32_t count{module.words[i] >> 16};
        if (count == 0 || i + count > module.words.size()) {
            throw std::runtime_error("malformed module");
        }
        if (static_cast<spv::Op>(module.words[i] & 0xffff) == spv::Op::OpConstant && count == 4) {
            module.constants[module.words[i + 2]] = module.words[i + 3];
        }
        i += count;
    }
    Validate(module.words, name);
    return module;
}

// Calls visit(opcode, words) for each instruction
template <typename Visit>
void ForEach(const Module& module, Visit&& visit) {
    for (size_t i = 5; i < module.words.size();) {
        const uint32_t count{module.words[i] >> 16};
        visit(static_cast<spv::Op>(module.words[i] & 0xffff), module.words.data() + i);
        i += count;
    }
}

struct Program {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{4};
    IR::Block* block{block_pool.Create(inst_pool)};
    IR::Program program{};

    explicit Program(Shader::Stage stage) {
        program.stage = stage;
        program.workgroup_size = {1, 1, 1};
        program.invocations = 1;
        program.output_vertices = 1;
    }

    void Finish() {
        program.blocks.push_back(block);
        program.post_order_blocks.push_back(block);
        program.syntax_list.push_back(
            {.data{.block = block}, .type = IR::AbstractSyntaxNode::Type::Block});
        program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    }
};

const char* StageName(Shader::Stage stage) {
    switch (stage) {
    case Shader::Stage::Compute:
        return "compute";
    case Shader::Stage::TessellationControl:
        return "tessellation control";
    case Shader::Stage::Fragment:
        return "fragment";
    default:
        return "vertex";
    }
}

void Barriers() {
    // BAR: compute and tessellation control, the stages that allow a control barrier
    for (const Shader::Stage stage : {Shader::Stage::Compute, Shader::Stage::TessellationControl}) {
        Program source{stage};
        source.block->PrependNewInst(source.block->end(), IR::Opcode::Barrier, {});
        source.Finish();
        const std::string name{std::string{"BAR in "} + StageName(stage)};
        const Module module{Emit(source.program, stage == Shader::Stage::Compute ? "bar_compute"
                                                                                 : "bar_tess")};
        int barriers{};
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op != spv::Op::OpControlBarrier) {
                return;
            }
            ++barriers;
            const uint32_t execution{module.constants.at(w[1])};
            const uint32_t memory{module.constants.at(w[2])};
            const uint32_t semantics{module.constants.at(w[3])};
            Check(execution == static_cast<uint32_t>(spv::Scope::Workgroup),
                  name + ": Workgroup execution scope");
            if (stage == Shader::Stage::Compute) {
                Check(memory == static_cast<uint32_t>(spv::Scope::Workgroup),
                      name + ": Workgroup memory scope");
                Check(semantics != 0, name + ": orders workgroup memory");
            } else {
                Check(memory == static_cast<uint32_t>(spv::Scope::Invocation),
                      name + ": Invocation memory scope, got " + std::to_string(memory));
                Check(semantics == 0, name + ": no semantics, got " + std::to_string(semantics));
            }
        });
        Check(barriers == 1, name + ": one control barrier");
    }
    // MEMBAR.CTA: the Workgroup scope only in compute
    for (const Shader::Stage stage :
         {Shader::Stage::Compute, Shader::Stage::Fragment, Shader::Stage::VertexB}) {
        Program source{stage};
        source.block->PrependNewInst(source.block->end(), IR::Opcode::WorkgroupMemoryBarrier, {});
        source.Finish();
        const std::string name{std::string{"MEMBAR.CTA in "} + StageName(stage)};
        const Module module{Emit(source.program, std::string{"membar_"} +
                                                     (stage == Shader::Stage::Compute ? "compute"
                                                      : stage == Shader::Stage::Fragment
                                                          ? "fragment"
                                                          : "vertex"))};
        int barriers{};
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op != spv::Op::OpMemoryBarrier) {
                return;
            }
            ++barriers;
            const uint32_t scope{module.constants.at(w[1])};
            const uint32_t expected{static_cast<uint32_t>(
                stage == Shader::Stage::Compute ? spv::Scope::Workgroup : spv::Scope::Device)};
            Check(scope == expected, name + ": memory scope " + std::to_string(scope) +
                                         ", expected " + std::to_string(expected));
        });
        Check(barriers == 1, name + ": one memory barrier");
    }
}

// A tessellation evaluation program whose header lists generic 0 as its only output, stores
// generic 0 by index, and the position and generic 1 directly.
void IndexedStores() {
    HeaderEnvironment env{Shader::Stage::TessellationEval};
    env.Header().vtg.omap_generic_vector[0] = 0x0f;
    Program source{Shader::Stage::TessellationEval};
    IR::IREmitter ir{*source.block};
    const IR::U32 vertex{ir.Imm32(0)};
    for (uint32_t component = 0; component < 4; ++component) {
        ir.SetAttribute(IR::Attribute::PositionX + component, ir.Imm32(1.0f), vertex);
    }
    ir.SetAttribute(IR::Attribute::Generic1X, ir.Imm32(0.5f), vertex);
    ir.SetAttributeIndexed(ir.Imm32(static_cast<uint32_t>(IR::Attribute::Generic0X) * 4),
                           ir.Imm32(2.0f), vertex);
    source.Finish();
    Shader::Optimization::CollectShaderInfoPass(env, source.program);
    const Shader::Info& info{source.program.info};
    Check(info.stores_indexed_attributes, "the program stores attributes by index");
    Check(info.stores.Generic(0), "generic 0, listed by the header, is an output");
    Check(info.stores.AnyComponent(IR::Attribute::PositionX),
          "the position, stored directly, stays an output");
    Check(info.stores.Generic(1), "generic 1, stored directly, stays an output");
    Check(info.indexed_stores.Generic(0), "indexed stores may write generic 0");
    Check(!info.indexed_stores.Generic(1), "indexed stores can't reach generic 1");
    Check(!info.indexed_stores.AnyComponent(IR::Attribute::PositionX),
          "indexed stores can't reach the position");

    const Module module{Emit(source.program, "indexed_stores")};
    // The indexed store function switches over generic 0 only: one case
    int cases{-1};
    ForEach(module, [&](spv::Op op, const uint32_t* w) {
        if (op == spv::Op::OpSwitch) {
            cases = static_cast<int>(((w[0] >> 16) - 3) / 2);
        }
    });
    Check(cases == 1, "the indexed store switch has one case, got " + std::to_string(cases));
}

// The tessellation levels are outputs that a control program can read back, and inputs of the
// evaluation program.
void TessellationLevels() {
    const auto emit{[](Shader::Stage stage, IR::Patch patch, bool writes, const char* name) {
        HeaderEnvironment env{stage};
        Program source{stage};
        IR::IREmitter ir{*source.block};
        if (writes) {
            ir.SetPatch(patch, ir.Imm32(2.0f));
        }
        const IR::F32 level{ir.GetPatch(patch)};
        if (stage == Shader::Stage::TessellationControl) {
            ir.SetPatch(IR::Patch::Component0, level);
        } else {
            ir.SetAttribute(IR::Attribute::PositionX, level, ir.Imm32(0));
        }
        source.Finish();
        Shader::Optimization::CollectShaderInfoPass(env, source.program);
        return Emit(source.program, name);
    }};
    const auto count{[](const Module& module, spv::BuiltIn built_in, spv::StorageClass storage) {
        std::map<uint32_t, uint32_t> variables;
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op == spv::Op::OpVariable) {
                variables[w[2]] = w[3];
            }
        });
        int found{};
        ForEach(module, [&](spv::Op op, const uint32_t* w) {
            if (op == spv::Op::OpDecorate &&
                w[2] == static_cast<uint32_t>(spv::Decoration::BuiltIn) &&
                w[3] == static_cast<uint32_t>(built_in)) {
                found += variables.at(w[1]) == static_cast<uint32_t>(storage) ? 1 : 100;
            }
        });
        return found;
    }};
    using spv::BuiltIn;
    using spv::StorageClass;
    const Module control{emit(Shader::Stage::TessellationControl, IR::Patch::TessellationLodRight,
                              true, "tess_control_outer")};
    Check(count(control, BuiltIn::TessLevelOuter, StorageClass::Output) == 1,
          "a control program reads its outer levels from one output");
    Check(count(control, BuiltIn::TessLevelInner, StorageClass::Output) == 0,
          "levels that are not used are not declared");
    const Module unwritten{emit(Shader::Stage::TessellationControl,
                                IR::Patch::TessellationLodInteriorV, false, "tess_control_inner")};
    Check(count(unwritten, BuiltIn::TessLevelInner, StorageClass::Output) == 1,
          "a control program can read a level it does not write");
    const Module outer{emit(Shader::Stage::TessellationEval, IR::Patch::TessellationLodLeft, false,
                            "tess_eval_outer")};
    Check(count(outer, BuiltIn::TessLevelOuter, StorageClass::Input) == 1,
          "an evaluation program reads the outer levels from an input");
    const Module inner{emit(Shader::Stage::TessellationEval, IR::Patch::TessellationLodInteriorU,
                            false, "tess_eval_inner")};
    Check(count(inner, BuiltIn::TessLevelInner, StorageClass::Input) == 1,
          "an evaluation program reads the inner levels from an input");
}

} // Anonymous namespace

int main(int argc, char** argv) {
    const auto run{[&](const char* name, void (*section)()) {
        if (argc < 2 || std::strcmp(argv[1], name) == 0) {
            try {
                section();
            } catch (const std::exception& e) {
                Check(false, std::string{name} + " threw: " + e.what());
            }
        }
    }};
    run("barriers", Barriers);
    run("indexed", IndexedStores);
    run("levels", TessellationLevels);
    if (failures != 0) {
        std::printf("barrier outputs: %u failures\n", failures);
        return 1;
    }
    std::printf("barrier outputs: all checks passed\n");
    return 0;
}
