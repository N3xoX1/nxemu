// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell programs written by hand from the instruction encodings, translated by the production
// recompiler. The control flow is run over the syntax list the backends emit; the SPIR-V modules are
// checked for types that do not agree and for the built-ins they declare, and the half conversions
// are evaluated. If NXEMU_SPIRV_VAL names spirv-val, each module is also validated with it.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_shader_recompiler/profile.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/runtime_info.h"

VideoSettings videoSettings{};
namespace IR = Shader::IR;
using Shader::Stage;
using Shader::TextureType;
using U32 = std::uint32_t;
using U64 = std::uint64_t;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}

constexpr U64 AlwaysTrue = 7ULL << 16;
constexpr U64 PredicateMask = 0xFULL << 16;
constexpr U64 IfP0 = 0;           // P0 is never written: false
constexpr U64 IfNotP0 = 8ULL << 16;
constexpr U64 Nop = 0x50B0000000070F00ULL;
constexpr U64 Sched = 0x001F8000FC0007E0ULL;
constexpr U64 Exit = 0xE30000000007000FULL;
constexpr U64 Return = 0xE32000000007000FULL;

constexpr U64 When(U64 predicate, U64 instruction) {
    return (instruction & ~PredicateMask) | predicate;
}
constexpr U64 Offset(U32 pc, U32 target) {
    return U64{(target - (pc + 8)) & 0xFFFFFF} << 20;
}
constexpr U64 Branch(U32 pc, U32 target) { return 0xE24000000007000FULL | Offset(pc, target); }
constexpr U64 Call(U32 pc, U32 target) { return 0xE260000000000040ULL | Offset(pc, target); }
constexpr U64 PushReturn(U32 pc, U32 target) { return 0xE270000000000040ULL | Offset(pc, target); }
// STS [offset], reg
constexpr U64 StoreShared(U32 offset, U32 reg = 255) {
    return 0xEF5C000000000000ULL | AlwaysTrue | U64{offset} << 20 | 255ULL << 8 | reg;
}
// MOV reg, c0[offset]
constexpr U64 MovCbuf(U32 reg, U32 offset) {
    return 0x4C98078000000000ULL | AlwaysTrue | U64{offset / 4} << 20 | reg;
}
// MOV32I reg, value
constexpr U64 MovImm(U32 reg, U32 value) {
    return 0x0100000000000000ULL | AlwaysTrue | U64{value} << 20 | 0xFULL << 12 | reg;
}
// AST.32 a[address], reg
constexpr U64 StoreAttribute(U32 address, U32 reg = 255) {
    return 0xEFF07F8000070000ULL | 255ULL << 8 | U64{address} << 20 | reg;
}
// ALD.32 R2, a[0x80] then ALD.32 R0, a[R2 + 0x80]
constexpr U64 LoadGeneric0 = 0xEFD87F800807FF02ULL;
constexpr U64 LoadIndexed = 0xEFD87F8008070200ULL;

using Code = std::map<U32, U64>;

class Environment final : public Shader::Environment {
public:
    Environment(Stage stage_, Code code_, TextureType texture_type_ = TextureType::Color2D)
        : code{std::move(code_)}, texture_type{texture_type_} {
        stage = stage_;
        sph.common0.sph_type.Assign(1);
        sph.common0.shader_type.Assign(stage == Stage::VertexB               ? 1
                                       : stage == Stage::TessellationControl ? 2
                                       : stage == Stage::TessellationEval    ? 3
                                                                             : 4);
        sph.common2.threads_per_input_primitive.Assign(stage == Stage::Geometry ? 1 : 3);
        sph.common3.output_topology.Assign(Shader::OutputTopology::PointList);
        sph.common4.max_output_vertices.Assign(1);
    }
    Shader::ProgramHeader& Header() { return sph; }
    std::array<U32, 2> table{}; // c0[0] and c0[4]
    std::array<U32, 3> workgroup{1, 1, 1};

    U64 ReadInstruction(U32 address) override {
        if (++reads > 4096) {
            throw std::runtime_error("the analysis ran away");
        }
        const auto it = code.find(address);
        return it != code.end() ? it->second : address % 32 == 0 ? Sched : Nop;
    }
    U32 ReadCbufValue(U32, U32 offset) override { return offset < 8 ? table[offset / 4] : 0; }
    TextureType ReadTextureType(U32) override { return texture_type; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(U32) override { return {}; }
    bool IsTexturePixelFormatInteger(U32) override { return false; }
    U32 ReadViewportTransformState() override { return 1; }
    U32 TextureBoundBuffer() const override { return 0; }
    U32 LocalMemorySize() const override { return 0; }
    U32 SharedMemorySize() const override { return 256; }
    std::array<U32, 3> WorkgroupSize() const override { return workgroup; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(U32, U32) override { return std::nullopt; }
    void Dump(U64, U64) override {}

private:
    Code code;
    TextureType texture_type;
    U32 reads{};
};

struct Translation {
    Shader::ObjectPool<IR::Inst> inst_pool{8192};
    Shader::ObjectPool<IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg;
    IR::Program program;

    Translation(Environment& env, U32 start)
        : cfg{env, flow_pool, start},
          program{Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, Host())} {}

    static Shader::HostTranslateInfo Host() {
        Shader::HostTranslateInfo host{};
        host.support_float16 = true;
        return host;
    }
};

// Instructions one after the other from 0x8, for programs without branches
Code Straight(const std::vector<U64>& instructions) {
    Code code;
    U32 address = 8;
    for (const U64 instruction : instructions) {
        address += address % 32 == 0 ? 8 : 0;
        code[address] = instruction;
        address += 8;
    }
    return code;
}

// Runs the program over its syntax list and returns the shared memory offsets it stores to, in
// order. It knows the instructions these programs translate to.
class Interpreter {
public:
    explicit Interpreter(const IR::Program& program) : list{program.syntax_list} {}

    std::vector<U32> Run() {
        using Type = IR::AbstractSyntaxNode::Type;
        for (std::size_t index = 0, steps = 0; index < list.size(); ++index) {
            if (++steps > 1000) {
                throw std::runtime_error("the program does not end");
            }
            const auto& node = list[index];
            switch (node.type) {
            case Type::Block:
                RunBlock(*node.data.block);
                break;
            case Type::If:
                if (!Flag(node.data.if_node.cond)) {
                    index = Find([&](const auto& other) {
                        return other.type == Type::EndIf && other.data.end_if.merge == node.data.if_node.merge;
                    });
                }
                break;
            case Type::Repeat:
                if (Flag(node.data.repeat.cond)) {
                    index = Find([&](const auto& other) {
                                return other.type == Type::Block && other.data.block == node.data.repeat.loop_header;
                            }) - 1;
                }
                break;
            case Type::Break:
                if (Flag(node.data.break_node.cond)) {
                    index = Find([&](const auto& other) {
                        return other.type == Type::Repeat && other.data.repeat.merge == node.data.break_node.merge;
                    });
                }
                break;
            case Type::Return:
                return stores;
            case Type::Unreachable:
                throw std::runtime_error("ran into an unreachable node");
            default:
                break;
            }
        }
        throw std::runtime_error("ran past the end of the program");
    }

private:
    bool Flag(const IR::Value& operand) const {
        const IR::Value value = operand.Resolve();
        return value.IsImmediate() ? value.U1() : flags.at(value.Inst());
    }

    template <typename Match>
    std::size_t Find(Match&& match) const {
        const auto it = std::find_if(list.begin(), list.end(), match);
        if (it == list.end()) {
            throw std::runtime_error("no such syntax node");
        }
        return static_cast<std::size_t>(it - list.begin());
    }

    void RunBlock(const IR::Block& block) {
        // Phi nodes read the values from before the block, all at once
        std::vector<std::pair<const IR::Inst*, bool>> phis;
        for (const IR::Inst& inst : block.Instructions()) {
            for (std::size_t arg = 0; inst.GetOpcode() == IR::Opcode::Phi && arg < inst.NumArgs(); ++arg) {
                if (inst.PhiBlock(arg) == previous && inst.Flags<IR::Type>() == IR::Type::U1) {
                    phis.emplace_back(&inst, Flag(inst.Arg(arg)));
                }
            }
        }
        for (const auto& [phi, value] : phis) {
            flags[phi] = value;
        }
        for (const IR::Inst& inst : block.Instructions()) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::UndefU1:
                flags[&inst] = false;
                break;
            case IR::Opcode::ConditionRef:
                flags[&inst] = Flag(inst.Arg(0));
                break;
            case IR::Opcode::LogicalNot:
                flags[&inst] = !Flag(inst.Arg(0));
                break;
            case IR::Opcode::WriteSharedU32:
                stores.push_back(inst.Arg(0).U32());
                break;
            default:
                break;
            }
        }
        previous = &block;
    }

    const IR::AbstractSyntaxList& list;
    std::unordered_map<const IR::Inst*, bool> flags;
    const IR::Block* previous{};
    std::vector<U32> stores;
};

void CheckOrder(const char* name, Code code, U32 start, const std::vector<U32>& expected) {
    try {
        Environment env{Stage::Compute, std::move(code)};
        const Translation translation{env, start};
        const std::vector<U32> stores = Interpreter{translation.program}.Run();
        std::string text;
        for (const U32 store : stores) {
            text += " " + std::to_string(store);
        }
        Check(stores == expected, std::string{name} + ": the stores ran as" + text);
    } catch (const std::exception& error) {
        Check(false, std::string{name} + ": " + error.what());
    }
}

void TestControlFlow() {
    CheckOrder("branch below the entry point",
               {{0x8, StoreShared(4)}, {0x10, Exit}, {0x108, StoreShared(0)}, {0x110, Branch(0x110, 0x8)}}, 0x100, {0, 4});
    CheckOrder("branch below the entry point and back",
               {{0x8, StoreShared(4)}, {0x10, Branch(0x10, 0x118)}, {0x108, StoreShared(0)},
                {0x110, Branch(0x110, 0x8)}, {0x118, StoreShared(8)}, {0x128, Exit}}, 0x100, {0, 4, 8});
    for (const bool taken : {false, true}) {
        CheckOrder("conditional branch below the entry point",
                   {{0x8, StoreShared(4)}, {0x10, Exit}, {0x108, StoreShared(0)},
                    {0x110, When(taken ? IfNotP0 : IfP0, Branch(0x110, 0x8))}, {0x118, StoreShared(8)}, {0x128, Exit}},
                   0x100, taken ? std::vector<U32>{0, 4} : std::vector<U32>{0, 8});
        CheckOrder("predicated first instruction",
                   {{0x8, StoreShared(4)}, {0x10, Exit}, {0x108, When(taken ? IfNotP0 : IfP0, Exit)},
                    {0x110, StoreShared(0)}, {0x118, Branch(0x118, 0x8)}},
                   0x100, taken ? std::vector<U32>{} : std::vector<U32>{0, 4});
    }
    CheckOrder("function that branches below its entry point",
               {{0x8, StoreShared(4)}, {0x10, Return}, {0x108, StoreShared(0)}, {0x110, Branch(0x110, 0x8)},
                {0x208, StoreShared(8)}, {0x210, Call(0x210, 0x108)}, {0x218, StoreShared(12)},
                {0x228, Call(0x228, 0x108)}, {0x230, Exit}}, 0x200, {8, 0, 4, 12, 0, 4});
    CheckOrder("lowest block first",
               {{0x8, StoreShared(0)}, {0x10, Branch(0x10, 0x48)}, {0x28, StoreShared(4)}, {0x30, Exit},
                {0x48, StoreShared(8)}, {0x50, Branch(0x50, 0x28)}}, 0, {0, 8, 4});

    // PRET pushes the address the next RET goes to
    CheckOrder("return to a pushed address",
               {{0x8, PushReturn(0x8, 0x48)}, {0x10, StoreShared(0)}, {0x18, Return}, {0x28, StoreShared(4)},
                {0x30, Exit}, {0x48, StoreShared(8)}, {0x50, Exit}}, 0, {0, 8});
    CheckOrder("return to a pushed address, then to the caller",
               {{0x8, Call(0x8, 0x108)}, {0x10, StoreShared(12)}, {0x18, Exit},
                {0x108, PushReturn(0x108, 0x128)}, {0x110, StoreShared(0)}, {0x118, Return},
                {0x128, StoreShared(4)}, {0x130, Return}}, 0, {0, 4, 12});

    // A function below the program picks one of two stores with an indirect branch on R4
    Environment env{Stage::Compute,
                    {{0x8, 0x3820000000000000ULL | AlwaysTrue | 1ULL << 20 | 4ULL << 8 | 3},  // IMNMX R3, R4, 1
                     {0x10, 0x3848000000000000ULL | AlwaysTrue | 2ULL << 20 | 3ULL << 8 | 2}, // SHL R2, R3, 2
                     {0x18, 0xEF94000000000000ULL | AlwaysTrue | 2ULL << 8 | 1},              // LDC R1, c0[R2]
                     {0x28, 0xE25000000007000FULL | 1ULL << 8},                               // BRX R1
                     {0x30, StoreShared(0)}, {0x38, Return}, {0x48, StoreShared(4)}, {0x50, Return},
                     {0x108, Call(0x108, 0x8)}, {0x110, Exit}}};
    env.table = {0x30 - 0x28 - 8, 0x48 - 0x28 - 8};
    try {
        const Translation translation{env, 0x100};
        std::set<U32> stores;
        for (const IR::Block* const block : translation.program.blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::WriteSharedU32) {
                    stores.insert(inst.Arg(0).U32());
                }
            }
        }
        Check(stores == std::set<U32>{0, 4}, "indirect branch in a function below the program: targets");
    } catch (const std::exception& error) {
        Check(false, std::string{"indirect branch in a function below the program: "} + error.what());
    }
}

// The parts of a SPIR-V module the checks need
struct Module {
    struct Instruction {
        spv::Op op;
        std::vector<U32> words; // operands, with the result type and result first
    };
    std::vector<U32> binary;
    std::vector<Instruction> instructions;
    std::map<U32, const Instruction*> types;     // type id to its declaration
    std::map<U32, U32> value_types;              // value id to its type
    std::map<U32, std::set<U32>> built_ins;      // built-in to what it decorates
    std::map<U32, std::map<U32, U32>> decorations; // id to decoration and its first operand

    explicit Module(std::vector<U32> binary_) : binary{std::move(binary_)} {
        for (std::size_t at = 5; at < binary.size();) {
            const U32 count = binary[at] >> 16;
            if (count == 0 || at + count > binary.size()) {
                throw std::runtime_error("malformed module");
            }
            instructions.push_back({static_cast<spv::Op>(binary[at] & 0xFFFF),
                                    {binary.begin() + at + 1, binary.begin() + at + count}});
            at += count;
        }
        for (const Instruction& inst : instructions) {
            const std::vector<U32>& w = inst.words;
            switch (inst.op) {
            case spv::Op::OpTypeBool:
            case spv::Op::OpTypeInt:
            case spv::Op::OpTypeFloat:
            case spv::Op::OpTypeVector:
            case spv::Op::OpTypeArray:
            case spv::Op::OpTypePointer:
            case spv::Op::OpTypeStruct:
                types[w[0]] = &inst;
                break;
            case spv::Op::OpDecorate:
                decorations[w[0]][w[1]] = w.size() > 2 ? w[2] : 0;
                if (w[1] == static_cast<U32>(spv::Decoration::BuiltIn)) {
                    built_ins[w[2]].insert(w[0]);
                }
                break;
            case spv::Op::OpMemberDecorate:
                if (w[2] == static_cast<U32>(spv::Decoration::BuiltIn)) {
                    built_ins[w[3]].insert(w[0]);
                }
                break;
            default:
                if (w.size() >= 2 && types.contains(w[0]) && inst.op != spv::Op::OpStore && inst.op != spv::Op::OpName) {
                    value_types[w[1]] = w[0];
                }
                break;
            }
        }
    }

    // What a pointer value points to
    U32 Pointee(U32 pointer) const { return types.at(value_types.at(pointer))->words[2]; }

    bool HasBuiltIn(spv::BuiltIn built_in) const { return built_ins.contains(static_cast<U32>(built_in)); }

    // Position is also an output, so look for what the Input variables hold
    bool HasInput(spv::BuiltIn built_in) const {
        const auto found = built_ins.find(static_cast<U32>(built_in));
        for (const Instruction& inst : instructions) {
            if (found == built_ins.end() || inst.op != spv::Op::OpVariable ||
                inst.words[2] != static_cast<U32>(spv::StorageClass::Input)) {
                continue;
            }
            U32 type = Pointee(inst.words[1]);
            while (types.contains(type) && types.at(type)->op == spv::Op::OpTypeArray) {
                type = types.at(type)->words[1];
            }
            if (found->second.contains(inst.words[1]) || found->second.contains(type)) {
                return true;
            }
        }
        return false;
    }

    void CheckTypes(const std::string& name) const {
        for (const Instruction& inst : instructions) {
            const std::vector<U32>& w = inst.words;
            if (inst.op == spv::Op::OpStore && value_types.contains(w[0]) && value_types.contains(w[1])) {
                Check(Pointee(w[0]) == value_types.at(w[1]), name + ": a store of another type than its variable");
            } else if (inst.op == spv::Op::OpVariable && w.size() == 4 && value_types.contains(w[3])) {
                Check(Pointee(w[1]) == value_types.at(w[3]), name + ": an initializer of another type than its variable");
            } else if (inst.op == spv::Op::OpAccessChain) {
                // Each index goes one level down, to the type the pointer is declared with
                U32 type = Pointee(w[2]);
                for (std::size_t i = 3; i < w.size() && types.contains(type); ++i) {
                    Check(value_types.contains(w[i]), name + ": an index that is not declared");
                    const Instruction& outer = *types.at(type);
                    type = outer.words[1];
                }
                Check(type == Pointee(w[1]), name + ": an access chain to another type");
            } else if (inst.op == spv::Op::OpCompositeConstruct && types.contains(w[0])) {
                Check(types.at(w[0])->op != spv::Op::OpTypeFloat && types.at(w[0])->op != spv::Op::OpTypeInt,
                      name + ": a scalar built as a composite");
            }
        }
    }
};

void Validate(const std::vector<U32>& words, const std::string& name) {
    const char* const validator = std::getenv("NXEMU_SPIRV_VAL");
    if (validator == nullptr || *validator == '\0') {
        return;
    }
    const std::string path = "maxwell_programs_" + name + ".spv";
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(words.data()),
                                                static_cast<std::streamsize>(words.size() * sizeof(U32)));
    const std::string command = std::string{"\""} + validator + "\" --target-env vulkan1.3 \"" + path + "\"";
    Check(std::system(command.c_str()) == 0, name + ": spirv-val");
    std::remove(path.c_str());
}

Module Emit(const std::string& name, IR::Program& program, Shader::RuntimeInfo runtime = {}, bool emulate_half_denormals = false) {
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.support_viewport_index_layer_non_geometry = true;
    profile.support_multi_viewport = true;
    profile.max_user_clip_distances = 8;
    profile.support_float_controls = !emulate_half_denormals;
    runtime.previous_stage_stores = program.info.loads;
    runtime.tess_primitive = Shader::TessPrimitive::Triangles;
    Shader::Backend::Bindings bindings{};
    Module module{Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings)};
    module.CheckTypes(name);
    Validate(module.binary, name);
    return module;
}

void TestHeaderInputs() {
    const std::map<Stage, std::string> stages{{Stage::VertexB, "vertex"}, {Stage::TessellationControl, "tess_control"},
                                              {Stage::TessellationEval, "tess_eval"}, {Stage::Geometry, "geometry"}};
    for (const auto& [stage, stage_name] : stages) {
        const std::string name = "header_inputs_" + stage_name;
        Environment env{stage, Straight({LoadGeneric0, LoadIndexed, StoreAttribute(0x80, 0), Exit})};
        // The header lists generic 0 and every system input an indexed load could be given
        Shader::ProgramHeader& sph = env.Header();
        sph.vtg.imap_generic_vector[0] = 0x0F;
        sph.vtg.imap_systemb.primitive_array_id.Assign(1);
        sph.vtg.imap_systemb.rt_array_index.Assign(1);
        sph.vtg.imap_systemb.position_x.Assign(1);
        sph.vtg.imap_systemb.position_y.Assign(1);
        sph.vtg.imap_systemb.position_z.Assign(1);
        sph.vtg.imap_systemb.position_w.Assign(1);
        sph.vtg.point_sprite_s.Assign(1);
        sph.vtg.point_sprite_t.Assign(1);
        sph.vtg.tessellation_eval_point_u.Assign(1);
        sph.vtg.tessellation_eval_point_v.Assign(1);
        sph.vtg.instance_id.Assign(1);
        sph.vtg.vertex_id.Assign(1);
        Translation translation{env, 0};
        const Module module = Emit(name, translation.program);
        const bool vertex = stage == Stage::VertexB;
        Check(!module.HasInput(spv::BuiltIn::Layer), name + ": a layer input");
        Check(!module.HasInput(spv::BuiltIn::PointCoord), name + ": a point coordinate input");
        Check(module.HasInput(spv::BuiltIn::Position) == !vertex, name + ": the position input");
        Check(module.HasInput(spv::BuiltIn::PrimitiveId) == !vertex, name + ": the primitive id input");
        Check(module.HasInput(spv::BuiltIn::TessCoord) == (stage == Stage::TessellationEval), name + ": the tessellation coordinate");
        Check(module.HasInput(spv::BuiltIn::VertexIndex) == vertex, name + ": the vertex index");
        Check(module.HasInput(spv::BuiltIn::InstanceIndex) == vertex, name + ": the instance index");
    }
}

void TestTessellationControlOutputs() {
    constexpr U32 Layer = 0x64, ViewportIndex = 0x68, PointSize = 0x6C, Position = 0x70, ClipDistance = 0x2C0, ViewportMask = 0x3A0;
    Environment env{Stage::TessellationControl,
                    Straight({StoreAttribute(PointSize), StoreAttribute(Position), StoreAttribute(ClipDistance), StoreAttribute(0x80),
                              StoreAttribute(Layer), StoreAttribute(ViewportIndex), StoreAttribute(ViewportMask), Exit})};
    Translation translation{env, 0};
    const Module module = Emit("tess_control_outputs", translation.program);
    Check(module.HasBuiltIn(spv::BuiltIn::PointSize), "tess_control_outputs: the point size is written");
    Check(!module.HasBuiltIn(spv::BuiltIn::Layer) && !module.HasBuiltIn(spv::BuiltIn::ViewportIndex) &&
              !module.HasBuiltIn(spv::BuiltIn::ViewportMaskNV),
          "tess_control_outputs: outputs of the rasterizer");
}

void TestPositionFeedback() {
    constexpr std::size_t Position = 0x70 / 4;
    for (const U32 components : {4u, 3u}) {
        Environment env{Stage::VertexB, Straight({StoreAttribute(0x70), StoreAttribute(0x74), StoreAttribute(0x78), StoreAttribute(0x7C), Exit})};
        Translation translation{env, 0};
        Shader::RuntimeInfo runtime{};
        runtime.xfb_varyings[Position] = {.buffer = 1, .stride = 32, .offset = 8, .components = components};
        runtime.xfb_count = Position + 4;
        const std::string name = "position_feedback_" + std::to_string(components);
        const Module module = Emit(name, translation.program, runtime);
        const std::set<U32>& position = module.built_ins.at(static_cast<U32>(spv::BuiltIn::Position));
        const auto decorations = module.decorations.at(*position.begin());
        const auto value = [&](spv::Decoration decoration) {
            const auto it = decorations.find(static_cast<U32>(decoration));
            return it != decorations.end() ? static_cast<int>(it->second) : -1;
        };
        const bool captured = value(spv::Decoration::XfbBuffer) == 1 && value(spv::Decoration::XfbStride) == 32 && value(spv::Decoration::Offset) == 8;
        // A built-in can only be captured as a whole
        Check(components == 4 ? captured : value(spv::Decoration::XfbBuffer) == -1, name + ": the captured position");
    }
}

void TestGradients() {
    struct Case {
        const char* name;
        U64 type;
        TextureType texture;
        U32 width;
    };
    for (const Case& test : {Case{"txd_1d", 0, TextureType::Color1D, 1}, Case{"txd_1d_array", 1, TextureType::ColorArray1D, 1},
                             Case{"txd_2d", 2, TextureType::Color2D, 2}}) {
        for (const bool offset : {false, true}) {
            const std::string name = std::string{test.name} + (offset ? "_offset" : "");
            // TXD R4, R0, R8: coordinates at R0, derivatives at R8, offsets after the coordinates
            const U64 txd = 0xDE38000000000000ULL | AlwaysTrue | 2ULL << 36 | U64{offset} << 35 | 0xFULL << 31 | test.type << 28 | 8ULL << 20 | 4;
            Environment env{Stage::Compute,
                            Straight({MovCbuf(0, 0x10), MovImm(1, 0x00210000), MovImm(2, 0x00210000), MovCbuf(8, 0x20), MovCbuf(9, 0x24),
                                      MovCbuf(10, 0x28), MovCbuf(11, 0x2C), txd, StoreShared(0, 4), Exit}),
                            test.texture};
            Translation translation{env, 0};
            const Module module = Emit(name, translation.program);
            int samples = 0;
            for (const Module::Instruction& inst : module.instructions) {
                if (inst.op != spv::Op::OpImageSampleExplicitLod) {
                    continue;
                }
                ++samples;
                const U32 mask = static_cast<U32>(spv::ImageOperandsMask::Grad) | (offset ? static_cast<U32>(spv::ImageOperandsMask::ConstOffset) : 0);
                Check(inst.words[4] == mask, name + ": the image operands");
                for (std::size_t operand = 5; operand < inst.words.size(); ++operand) {
                    const Module::Instruction& type = *module.types.at(module.value_types.at(inst.words[operand]));
                    Check((type.op == spv::Op::OpTypeVector ? type.words[2] : 1) == test.width, name + ": the width of an operand");
                }
            }
            Check(samples == 1, name + ": one sample");
        }
    }
}

// Halves from floats with one of the guest's rounding modes, in the order of the encoding
enum class Rounding : U32 { Nearest, Down, Up, Zero };

double HalfValue(U32 half) {
    const int exponent = static_cast<int>(half >> 10 & 31);
    const double mantissa = half & 0x3FF;
    const double magnitude = exponent == 31 ? HUGE_VAL : exponent == 0 ? std::ldexp(mantissa, -24) : std::ldexp(mantissa + 1024, exponent - 25);
    return (half & 0x8000) != 0 ? -magnitude : magnitude;
}

U32 ReferenceHalf(float value, Rounding rounding) {
    const U32 sign = std::signbit(value) ? 0x8000 : 0;
    const double magnitude = std::fabs(static_cast<double>(value));
    U32 below = 0; // the largest half that is not above the magnitude
    for (U32 bit = 0x4000; bit != 0; bit >>= 1) {
        if ((below | bit) <= 0x7C00 && HalfValue(below | bit) <= magnitude) {
            below |= bit;
        }
    }
    if (HalfValue(below) == magnitude) {
        return sign | below;
    }
    const bool away = rounding == (sign != 0 ? Rounding::Down : Rounding::Up);
    if (rounding == Rounding::Nearest) {
        // The step after the largest half would be 65536
        const double above = below == 0x7BFF ? 65536.0 : HalfValue(below + 1);
        const double middle = (HalfValue(below) + above) / 2;
        return sign | (magnitude > middle || (magnitude == middle && (below & 1) != 0) ? below + 1 : below);
    }
    return sign | (away ? below + 1 : below);
}

// Evaluates a module without branches: every load gives `input`, and the last store is the result
U32 Evaluate(const Module& module, float input) {
    std::map<U32, std::vector<U32>> values; // one word per component, halves in the low bits
    const auto is_half = [&](U32 type) {
        const Module::Instruction* declared = module.types.at(type);
        return (declared->op == spv::Op::OpTypeVector ? module.types.at(declared->words[1]) : declared)->words.at(1) == 16;
    };
    const auto number = [&](U32 id) { return std::bit_cast<float>(values.at(id)[0]); };
    U32 result = 0;
    for (const Module::Instruction& inst : module.instructions) {
        const std::vector<U32>& w = inst.words;
        const auto set = [&](std::vector<U32> value) { values[w[1]] = std::move(value); };
        const auto set_float = [&](float value) { set({std::bit_cast<U32>(value)}); };
        const auto word = [&](std::size_t operand) { return values.at(w[operand])[0]; };
        switch (inst.op) {
        case spv::Op::OpConstant: set({w[2]}); break;
        case spv::Op::OpConstantNull: set({0, 0, 0, 0}); break;
        case spv::Op::OpLoad: set(std::vector<U32>(4, std::bit_cast<U32>(input))); break;
        case spv::Op::OpStore:
            if (values.contains(w[1])) {
                result = values.at(w[1])[0];
            }
            break;
        case spv::Op::OpCompositeConstruct: {
            std::vector<U32> value;
            for (std::size_t i = 2; i < w.size(); ++i) {
                value.push_back(values.at(w[i])[0]);
            }
            set(value);
            break;
        }
        case spv::Op::OpCompositeExtract: set({values.at(w[2]).at(w[3])}); break;
        case spv::Op::OpBitcast: {
            const bool from = is_half(module.value_types.at(w[2]));
            const bool to = is_half(w[0]);
            const std::vector<U32> value = values.at(w[2]);
            set(from == to ? value : to ? std::vector<U32>{value[0] & 0xFFFF, value[0] >> 16} : std::vector<U32>{value[0] | value[1] << 16});
            break;
        }
        case spv::Op::OpFConvert:
            if (is_half(w[0])) {
                set({ReferenceHalf(number(w[2]), Rounding::Nearest)});
            } else {
                set_float(static_cast<float>(HalfValue(word(2))));
            }
            break;
        case spv::Op::OpFNegate: set({word(2) ^ 0x80000000}); break;
        case spv::Op::OpFAdd: set_float(number(w[2]) + number(w[3])); break;
        case spv::Op::OpFMul: set_float(number(w[2]) * number(w[3])); break;
        case spv::Op::OpIAdd: set({word(2) + word(3)}); break;
        case spv::Op::OpISub: set({word(2) - word(3)}); break;
        case spv::Op::OpBitwiseAnd: set({word(2) & word(3)}); break;
        case spv::Op::OpBitwiseOr: set({word(2) | word(3)}); break;
        case spv::Op::OpShiftRightLogical: set({word(2) >> word(3)}); break;
        case spv::Op::OpConvertFToU: set({static_cast<U32>(number(w[2]))}); break;
        case spv::Op::OpFOrdLessThan: set({number(w[2]) < number(w[3])}); break;
        case spv::Op::OpFOrdGreaterThan: set({number(w[2]) > number(w[3])}); break;
        case spv::Op::OpSelect: set(word(2) != 0 ? values.at(w[3]) : values.at(w[4])); break;
        case spv::Op::OpExtInst:
            switch (w[3]) {
            case GLSLstd450FAbs: set({word(4) & 0x7FFFFFFF}); break;
            case GLSLstd450Trunc: set_float(std::trunc(number(w[4]))); break;
            case GLSLstd450Floor: set_float(std::floor(number(w[4]))); break;
            case GLSLstd450Ceil: set_float(std::ceil(number(w[4]))); break;
            case GLSLstd450RoundEven: set_float(std::nearbyint(number(w[4]))); break;
            default: throw std::runtime_error("unknown extended instruction " + std::to_string(w[3]));
            }
            break;
        default:
            break;
        }
    }
    return result & 0xFFFF;
}

void TestHalfRounding() {
    std::mt19937 random{3729};
    std::vector<float> inputs{0.0f, -0.0f, 1.0f, 1025.5f, -1025.5f, 65504.0f, 65519.0f, 65520.0f, -65520.0f, 1.0e9f, -1.0e9f, HUGE_VALF, -HUGE_VALF,
                              0x1p-24f, 0x1.8p-25f, -0x1.8p-25f, 0x1p-30f, -0x1p-30f, 0x1.FFFp-15f, -0x1.FFFp-15f, 0x1p-14f};
    for (int i = 0; i < 1500; ++i) {
        const float magnitude = std::ldexp(1.0f + static_cast<float>(random() >> 9) * 0x1p-23f, static_cast<int>(random() % 44) - 27);
        inputs.push_back((random() & 1) != 0 ? -magnitude : magnitude);
    }
    const char* const names[]{"nearest", "down", "up", "zero"};
    for (U32 mode = 0; mode < 4; ++mode) {
        for (const bool emulate : {false, true}) {
            const std::string name = std::string{"f2f_half_"} + names[mode] + (emulate ? "_emulated_denormals" : "");
            // F2F.F16.F32 R1, R0
            const U64 f2f = 0x5CA8000000000000ULL | AlwaysTrue | U64{mode} << 39 | 2ULL << 10 | 1ULL << 8 | 1;
            Environment env{Stage::Compute, Straight({MovCbuf(0, 0x10), f2f, StoreShared(0, 1), Exit})};
            Translation translation{env, 0};
            const Module module = Emit(name, translation.program, {}, emulate);
            U32 wrong = 0;
            float example = 0.0f;
            for (const float input : inputs) {
                if (Evaluate(module, input) != ReferenceHalf(input, static_cast<Rounding>(mode)) && wrong++ == 0) {
                    example = input;
                }
            }
            Check(wrong == 0, name + ": " + std::to_string(wrong) + " wrong halves, the first for " + std::to_string(example));
        }
    }
}

void TestScaledMultiply() {
    // FMUL.<rounding>.D2 R1, R0, R0, with the other modifiers of the denormals
    for (U64 rounding = 0; rounding < 4; ++rounding) {
        for (U64 fmz = 0; fmz < 3; ++fmz) {
            const std::string name = "fmul_scale_" + std::to_string(rounding) + "_" + std::to_string(fmz);
            try {
                const U64 fmul = 0x5C68000000000000ULL | AlwaysTrue | fmz << 44 | 1ULL << 41 | rounding << 39 | 1;
                Environment env{Stage::Compute, Straight({MovCbuf(0, 0x10), fmul, StoreShared(0, 1), Exit})};
                Translation translation{env, 0};
                Emit(name, translation.program);
            } catch (const std::exception& error) {
                Check(false, name + ": " + error.what());
            }
        }
    }
}

void TestBarriers() {
    // BAR.SYNC with an immediate or a register for the barrier index and for the number of threads
    constexpr U64 Sync = 0xF0A8000000000000ULL | AlwaysTrue | 0x80ULL << 32 | 7ULL << 39;
    constexpr U64 IndexImm = 1ULL << 43, CountImm = 1ULL << 44, CountRz = 255ULL << 20;
    struct Case {
        const char* name;
        U64 operands;
        bool supported;
    };
    for (const Case& test : {Case{"bar_sync_0", IndexImm | CountImm, true},
                             Case{"bar_sync_3", IndexImm | 3ULL << 8 | CountImm, true},
                             Case{"bar_sync_register_index", CountImm | 5ULL << 8, true},
                             Case{"bar_sync_count_rz", IndexImm | CountRz, true},
                             Case{"bar_sync_whole_group", IndexImm | CountImm | 64ULL << 20, true},
                             // Other threads may never reach these
                             Case{"bar_sync_half_group", IndexImm | CountImm | 32ULL << 20, false},
                             Case{"bar_sync_register_count", IndexImm | 5ULL << 20, false}}) {
        int barriers = 0;
        std::string error;
        try {
            Environment env{Stage::Compute, Straight({StoreShared(0), Sync | test.operands, StoreShared(4), Exit})};
            env.workgroup = {16, 4, 1};
            Translation translation{env, 0};
            const Module module = Emit(test.name, translation.program);
            for (const Module::Instruction& inst : module.instructions) {
                barriers += inst.op == spv::Op::OpControlBarrier ? 1 : 0;
            }
        } catch (const std::exception& exception) {
            error = exception.what();
        }
        Check(test.supported ? barriers == 1 : !error.empty(), std::string{test.name} + ": " + error);
    }
}

template <typename Test>
void Run(const char* name, Test&& test) {
    try {
        test();
    } catch (const std::exception& error) {
        Check(false, std::string{name} + ": " + error.what());
    }
}

} // namespace

int main() {
    Run("control flow", TestControlFlow);
    Run("header inputs", TestHeaderInputs);
    Run("tessellation control outputs", TestTessellationControlOutputs);
    Run("position feedback", TestPositionFeedback);
    Run("gradients", TestGradients);
    Run("half rounding", TestHalfRounding);
    Run("scaled multiply", TestScaledMultiply);
    Run("barriers", TestBarriers);
    std::printf("maxwell programs: %s\n", failures == 0 ? "OK" : "FAILED");
    return failures == 0 ? 0 : 1;
}
