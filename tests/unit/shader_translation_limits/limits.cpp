// SPDX-License-Identifier: GPL-2.0-or-later
// - demote: moving the demotes to the end of the program (needs_demote_reorder) must not change
//   what a program computes. Random programs with branches, loops and KIL are built with and without
//   it, and both syntax lists are run on random registers.
// - overflow: the overflow flag of a 32-bit addition, against 64-bit arithmetic. It was not set when
//   the first operand is negative and the sum is just below the range.
// - invocation: a tessellation control shader indexes its outputs with the invocation id, which was
//   only declared when the guest reads it.
// - coverage: PIXLD.COVMASK reads the sample mask of the fragment.
// - lod: TMML outside fragment shaders gives level zero, as no derivatives exist there.
// - cbuf: a constant buffer index the stage doesn't have is refused before arrays are indexed with it.
// An optional argument runs only the section of that name.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <spirv/unified1/spirv.hpp11>

#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};

namespace {
namespace IR = Shader::IR;
using Node = IR::AbstractSyntaxNode;
using Shader::Stage;
using Shader::Maxwell::Location;
using Shader::Maxwell::TranslatorVisitor;

unsigned failures{};
bool Check(bool ok, const std::string& label) {
    if (!ok && ++failures <= 30) {
        std::printf("FAIL: %s\n", label.c_str());
    }
    return ok;
}

class Environment final : public Shader::Environment {
public:
    explicit Environment(Stage stage_, const std::vector<uint64_t>& program = {}) {
        stage = stage_;
        start_address = 0;
        Location pc{0};
        for (const uint64_t word : program) {
            words.emplace(pc.Offset(), word);
            ++pc;
        }
    }
    uint64_t ReadInstruction(uint32_t address) override {
        const auto it{words.find(address)};
        return it != words.end() ? it->second : 0;
    }
    uint32_t ReadCbufValue(uint32_t index, uint32_t) override {
        highest_cbuf = std::max(highest_cbuf, index);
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
        return 1;
    }
    uint32_t TextureBoundBuffer() const override {
        return bound_buffer;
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

    uint32_t bound_buffer{2};
    uint32_t highest_cbuf{};

private:
    std::map<uint32_t, uint64_t> words;
};

constexpr uint64_t Pred(uint64_t index, bool negated = false) {
    return (index | (negated ? 8 : 0)) << 16;
}
constexpr uint64_t PT{Pred(7)};

// ISETP.EQ P[pred], PT, R[a], R[b], PT
constexpr uint64_t IsetpEq(uint64_t pred, uint64_t a, uint64_t b) {
    return 0x5B60000000000000ULL | PT | 7 | pred << 3 | a << 8 | b << 20 | uint64_t{7} << 39 |
           uint64_t{2} << 49;
}
constexpr uint64_t Iadd32i(uint64_t dest, uint64_t src, uint32_t imm, uint64_t pred = PT) {
    return 0x1C00000000000000ULL | pred | dest | src << 8 | uint64_t{imm} << 20;
}
constexpr uint64_t Kil(uint64_t pred) {
    return 0xE330000000000000ULL | pred | 0xF;
}
constexpr uint64_t EXIT{0xE300000000000000ULL | PT | 0xF};
uint64_t Bra(size_t from, size_t to, uint64_t pred) {
    const int64_t offset{int64_t{(Location{0} + static_cast<int>(to)).Offset()} -
                     int64_t{(Location{0} + static_cast<int>(from)).Offset()} - 8};
    return 0xE240000000000000ULL | pred | 0xF | (static_cast<uint64_t>(offset) & 0xFFFFFF) << 20;
}

/// Runs a syntax list on the registers, with the operations the programs below use
class Machine {
public:
    explicit Machine(const std::array<uint32_t, 8>& registers) : regs{registers} {}

    std::array<uint32_t, 8> regs;
    bool demoted{};

    /// False when the program doesn't end within the step limit
    bool Run(const IR::AbstractSyntaxList& list) {
        size_t steps{};
        for (size_t pc = 0; pc < list.size(); ++pc) {
            if (++steps > 2000) {
                return false;
            }
            const Node& node{list[pc]};
            switch (node.type) {
            case Node::Type::Block:
                for (const IR::Inst& inst : node.data.block->Instructions()) {
                    Execute(inst);
                }
                break;
            case Node::Type::If:
                if (Get(node.data.if_node.cond) == 0) {
                    pc = Find(list, pc, [&](const Node& n) {
                        return n.type == Node::Type::EndIf &&
                               n.data.end_if.merge == node.data.if_node.merge;
                    });
                }
                break;
            case Node::Type::Break:
                if (Get(node.data.break_node.cond) != 0) {
                    pc = Find(list, pc, [&](const Node& n) {
                        return n.type == Node::Type::Repeat &&
                               n.data.repeat.merge == node.data.break_node.merge;
                    });
                }
                break;
            case Node::Type::Repeat:
                if (Get(node.data.repeat.cond) != 0) {
                    pc = Find(list, 0, [&](const Node& n) {
                        return n.type == Node::Type::Block &&
                               n.data.block == node.data.repeat.loop_header;
                    }) - 1;
                }
                break;
            case Node::Type::Return:
                return true;
            case Node::Type::EndIf:
            case Node::Type::Loop:
                break;
            case Node::Type::Unreachable:
                throw std::runtime_error("reached the end without a return");
            }
        }
        throw std::runtime_error("ran past the list");
    }

private:
    template <typename Func>
    static size_t Find(const IR::AbstractSyntaxList& list, size_t from, Func&& func) {
        const auto it{std::find_if(list.begin() + static_cast<std::ptrdiff_t>(from), list.end(),
                                   func)};
        if (it == list.end()) {
            throw std::runtime_error("a node has no end");
        }
        return static_cast<size_t>(std::distance(list.begin(), it));
    }

    uint32_t Get(const IR::Value& value) {
        const IR::Value v{value.Resolve()};
        if (v.IsImmediate()) {
            return v.Type() == IR::Type::U1 ? (v.U1() ? 1 : 0) : v.U32();
        }
        const auto it{values.find(v.Inst())};
        if (it == values.end()) {
            throw std::runtime_error("a value is used before it is computed");
        }
        return it->second;
    }

    void Execute(const IR::Inst& inst) {
        const auto arg{[&](size_t index) { return Get(inst.Arg(index)); }};
        uint32_t result{};
        switch (inst.GetOpcode()) {
        case IR::Opcode::Prologue:
        case IR::Opcode::Epilogue:
        case IR::Opcode::Void:
            return;
        case IR::Opcode::DemoteToHelperInvocation:
            demoted = true;
            return;
        case IR::Opcode::Identity:
        case IR::Opcode::ConditionRef:
            result = arg(0);
            break;
        case IR::Opcode::GetRegister:
            result = regs.at(IR::RegIndex(inst.Arg(0).Reg()));
            break;
        case IR::Opcode::SetRegister:
            regs.at(IR::RegIndex(inst.Arg(0).Reg())) = arg(1);
            return;
        case IR::Opcode::GetPred:
            result = preds[static_cast<size_t>(inst.Arg(0).Pred())];
            break;
        case IR::Opcode::SetPred:
            preds[static_cast<size_t>(inst.Arg(0).Pred())] = arg(1);
            return;
        case IR::Opcode::GetGotoVariable:
            result = gotos[inst.Arg(0).U32()];
            break;
        case IR::Opcode::SetGotoVariable:
            gotos[inst.Arg(0).U32()] = arg(1);
            return;
        case IR::Opcode::IAdd32:
            result = arg(0) + arg(1);
            break;
        case IR::Opcode::IEqual:
            result = arg(0) == arg(1);
            break;
        case IR::Opcode::LogicalNot:
            result = arg(0) == 0;
            break;
        case IR::Opcode::LogicalAnd:
            result = arg(0) & arg(1);
            break;
        case IR::Opcode::LogicalOr:
            result = arg(0) | arg(1);
            break;
        default:
            throw std::runtime_error("operation " + std::string{IR::NameOf(inst.GetOpcode())});
        }
        values[&inst] = result;
    }

    std::array<uint32_t, 8> preds{};
    std::map<uint32_t, uint32_t> gotos;
    std::unordered_map<const IR::Inst*, uint32_t> values;
};

struct Structured {
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
    Shader::ObjectPool<IR::Inst> insts;
    Shader::ObjectPool<IR::Block> blocks;
    Environment env;
    IR::AbstractSyntaxList list;

    Structured(const std::vector<uint64_t>& program, bool reorder) : env{Stage::Fragment, program} {
        Shader::Maxwell::Flow::CFG cfg{env, flow_blocks, env.StartAddress()};
        Shader::HostTranslateInfo host{};
        host.needs_demote_reorder = reorder;
        list = Shader::Maxwell::BuildASL(insts, blocks, env, cfg, host);
    }

    /// The demotes that are still inside their loop or before other code
    size_t LastDemoteNode() const {
        size_t last{};
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].type != Node::Type::Block) {
                continue;
            }
            for (const IR::Inst& inst : list[i].data.block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::DemoteToHelperInvocation) {
                    last = i;
                }
            }
        }
        return last;
    }
};

/// Compares both builds of a program; the registers of a demoted fragment are never seen
void Compare(const std::vector<uint64_t>& program, std::mt19937& rng, const std::string& name) {
    std::optional<Structured> plain, moved;
    try {
        plain.emplace(program, false);
    } catch (const Shader::Exception&) {
        return; // Not a program the translator takes
    }
    try {
        moved.emplace(program, true);
    } catch (const std::exception& e) {
        Check(false, name + ": build with the reorder threw " + e.what());
        return;
    }
    for (int run = 0; run < 24; ++run) {
        std::array<uint32_t, 8> registers;
        for (uint32_t& value : registers) {
            value = rng() % 3;
        }
        Machine expected{registers}, result{registers};
        if (!expected.Run(plain->list)) {
            continue;
        }
        try {
            if (!Check(result.Run(moved->list), name + ": doesn't end after the reorder")) {
                return;
            }
        } catch (const std::exception& e) {
            Check(false, name + ": " + e.what());
            return;
        }
        if (!Check(result.demoted == expected.demoted, name + ": demote") ||
            !Check(expected.demoted || result.regs == expected.regs, name + ": registers")) {
            return;
        }
    }
}

void Demote() {
    std::mt19937 rng{1};
    // A demote alone in its branch still moves after the code that follows it
    {
        const std::vector<uint64_t> program{IsetpEq(0, 1, 2), Kil(Pred(0)), Iadd32i(3, 3, 5), EXIT};
        Compare(program, rng, "simple demote");
        const Structured plain{program, false}, moved{program, true};
        const auto writes_after{[](const Structured& s) {
            size_t count{};
            for (size_t i = s.LastDemoteNode() + 1; i < s.list.size(); ++i) {
                if (s.list[i].type != Node::Type::Block) {
                    continue;
                }
                for (const IR::Inst& inst : s.list[i].data.block->Instructions()) {
                    count += inst.GetOpcode() == IR::Opcode::SetRegister;
                }
            }
            return count;
        }};
        Check(writes_after(plain) == 1 && writes_after(moved) == 0,
              "simple demote: moves after the code");
    }
    Compare({IsetpEq(0, 1, 2), Bra(1, 5, Pred(0, true)), Iadd32i(3, 3, 5), Kil(PT),
             Iadd32i(4, 3, 1), Iadd32i(5, 3, 1), EXIT},
            rng, "demote with code beside it");
    Compare({IsetpEq(0, 1, 2), Kil(Pred(0)), Iadd32i(1, 1, 1), IsetpEq(1, 1, 3),
             Bra(4, 0, Pred(1, true)), EXIT},
            rng, "demote in a loop");
    Compare({IsetpEq(0, 1, 2), Kil(Pred(0)), IsetpEq(1, 3, 4), Bra(3, 6, Pred(1)),
             Iadd32i(5, 5, 1), Kil(PT), Iadd32i(6, 6, 1), EXIT},
            rng, "two demotes");

    for (int index = 0; index < 4000; ++index) {
        const size_t length{4 + rng() % 12};
        std::vector<uint64_t> program;
        for (size_t at = 0; at < length; ++at) {
            const uint64_t pred{rng() % 4 == 0 ? PT : Pred(rng() % 3, (rng() & 1) != 0)};
            switch (rng() % 7) {
            case 0:
            case 1:
                program.push_back(IsetpEq(rng() % 3, rng() % 8, rng() % 8));
                break;
            case 2:
            case 3:
                program.push_back(Iadd32i(rng() % 8, rng() % 8, 1 + rng() % 3, pred));
                break;
            case 4:
                program.push_back(Kil(pred));
                break;
            case 5: // Forward
                program.push_back(Bra(at, at + 1 + rng() % (length - at), pred));
                break;
            default: // Backward, never always taken
                program.push_back(Bra(at, rng() % (at + 1), Pred(rng() % 3, (rng() & 1) != 0)));
                break;
            }
        }
        program.push_back(EXIT);
        Compare(program, rng, "program " + std::to_string(index));
    }
}

struct Module {
    std::vector<std::vector<uint32_t>> instructions;

    explicit Module(const std::vector<uint32_t>& code) {
        for (size_t i = 5; i < code.size(); i += code[i] >> 16) {
            instructions.emplace_back(code.begin() + static_cast<std::ptrdiff_t>(i),
                                      code.begin() +
                                          static_cast<std::ptrdiff_t>(i + (code[i] >> 16)));
        }
    }
    static spv::Op Opcode(const std::vector<uint32_t>& inst) {
        return static_cast<spv::Op>(inst[0] & 0xFFFF);
    }
    /// The variable decorated with a built-in, zero when there is none
    uint32_t BuiltIn(spv::BuiltIn built_in) const {
        for (const auto& inst : instructions) {
            if (Opcode(inst) == spv::Op::OpDecorate &&
                inst[2] == static_cast<uint32_t>(spv::Decoration::BuiltIn) &&
                inst[3] == static_cast<uint32_t>(built_in)) {
                return inst[1];
            }
        }
        return 0;
    }
    bool IsLoaded(uint32_t variable) const {
        return variable != 0 && std::ranges::any_of(instructions, [&](const auto& inst) {
                   const spv::Op op{Opcode(inst)};
                   return (op == spv::Op::OpLoad || op == spv::Op::OpAccessChain) &&
                          inst[3] == variable;
               });
    }
};

struct Builder {
    Shader::ObjectPool<IR::Inst> inst_pool{64};
    Shader::ObjectPool<IR::Block> block_pool{8};
    IR::Block* block{block_pool.Create(inst_pool)};
    IR::Program program{};
    Shader::RuntimeInfo runtime{};

    explicit Builder(Stage stage) {
        program.stage = stage;
        program.workgroup_size = {1, 1, 1};
        program.blocks = {block};
        program.post_order_blocks = {block};
        program.syntax_list = {{.data{.block = block}, .type = Node::Type::Block},
                               {.type = Node::Type::Return}};
    }
    Module Emit() {
        Environment env{program.stage};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        Shader::Profile profile{};
        profile.supported_spirv = 0x00010300;
        Shader::Backend::Bindings bindings{};
        return Module{
            Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings)};
    }
};

/// The condition of the module's last 32-bit select, all its operands being constants
bool EvaluateLastSelect(const Module& module) {
    std::unordered_map<uint32_t, uint32_t> values;
    uint32_t condition{};
    for (const auto& inst : module.instructions) {
        const auto arg{[&](size_t index) { return values[inst.at(index)]; }};
        const auto signed_arg{[&](size_t index) { return static_cast<int32_t>(arg(index)); }};
        switch (Module::Opcode(inst)) {
        case spv::Op::OpConstant:
            values[inst[2]] = inst[3];
            break;
        case spv::Op::OpConstantTrue:
            values[inst[2]] = 1;
            break;
        case spv::Op::OpIAdd:
            values[inst[2]] = arg(3) + arg(4);
            break;
        case spv::Op::OpISub:
            values[inst[2]] = arg(3) - arg(4);
            break;
        case spv::Op::OpSGreaterThan:
            values[inst[2]] = signed_arg(3) > signed_arg(4);
            break;
        case spv::Op::OpSGreaterThanEqual:
            values[inst[2]] = signed_arg(3) >= signed_arg(4);
            break;
        case spv::Op::OpSLessThan:
            values[inst[2]] = signed_arg(3) < signed_arg(4);
            break;
        case spv::Op::OpSLessThanEqual:
            values[inst[2]] = signed_arg(3) <= signed_arg(4);
            break;
        case spv::Op::OpSelect:
            condition = arg(3);
            values[inst[2]] = arg(3) != 0 ? arg(4) : arg(5);
            break;
        default:
            break;
        }
    }
    return condition != 0;
}

void Overflow() {
    constexpr std::array<int32_t, 11> operands{
        std::numeric_limits<int32_t>::min(),
        std::numeric_limits<int32_t>::min() + 1,
        std::numeric_limits<int32_t>::min() + 2,
        -2,
        -1,
        0,
        1,
        2,
        std::numeric_limits<int32_t>::max() - 2,
        std::numeric_limits<int32_t>::max() - 1,
        std::numeric_limits<int32_t>::max(),
    };
    for (const int32_t a : operands) {
        for (const int32_t b : operands) {
            Builder s{Stage::Fragment};
            IR::IREmitter ir{*s.block};
            ir.Prologue();
            const IR::U32 sum{ir.IAdd(ir.Imm32(a), ir.Imm32(b))};
            const IR::U1 overflow{ir.GetOverflowFromOp(sum)};
            const IR::U32 value{ir.Select(overflow, ir.Imm32(3U), ir.Imm32(5U))};
            ir.SetFragColor(0, 0, ir.BitCast<IR::F32>(value));
            ir.Epilogue();
            const int64_t exact{int64_t{a} + int64_t{b}};
            const bool expected{exact != static_cast<int32_t>(exact)};
            Check(EvaluateLastSelect(s.Emit()) == expected,
                  "overflow of " + std::to_string(a) + " + " + std::to_string(b));
        }
    }
}

void Invocation() {
    Builder s{Stage::TessellationControl};
    IR::IREmitter ir{*s.block};
    ir.Prologue();
    ir.SetAttribute(IR::Attribute::PositionX, ir.Imm32(1.0f), ir.Imm32(0));
    ir.Epilogue();
    s.program.invocations = 3;
    const Module module{s.Emit()};
    Check(module.IsLoaded(module.BuiltIn(spv::BuiltIn::InvocationId)),
          "tessellation control outputs are indexed with the invocation id");
}

struct Translation {
    Shader::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool};
    IR::Program program;
    Environment env;

    explicit Translation(Stage stage) : env{stage} {
        program.stage = stage;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
    }
    void Run(void (TranslatorVisitor::*handler)(uint64_t), uint64_t word) {
        TranslatorVisitor visitor{env, block};
        (visitor.*handler)(word);
    }
    size_t Count(IR::Opcode opcode) const {
        return static_cast<size_t>(
            std::ranges::count_if(block.Instructions(), [&](const IR::Inst& inst) {
                return inst.GetOpcode() == opcode;
            }));
    }
};

template <typename Func>
std::string Refusal(Func&& func) {
    try {
        func();
        return {};
    } catch (const Shader::Exception& e) {
        return e.what();
    }
}

void Coverage() {
    // PIXLD.COVMASK R3, RZ
    constexpr uint64_t word{0xEFE8000000000000ULL | PT | 3 | uint64_t{0xFF} << 8 | uint64_t{1} << 31 |
                       uint64_t{7} << 45};
    Translation t{Stage::Fragment};
    const std::string refusal{Refusal([&] { t.Run(&TranslatorVisitor::PIXLD, word); })};
    Check(refusal.empty() && t.Count(IR::Opcode::SampleMaskIn) == 1,
          "PIXLD.COVMASK reads the sample mask " + refusal);

    Builder s{Stage::Fragment};
    IR::IREmitter ir{*s.block};
    ir.Prologue();
    ir.SetFragColor(0, 0, ir.BitCast<IR::F32>(ir.SampleMaskIn()));
    ir.Epilogue();
    const Module module{s.Emit()};
    Check(module.IsLoaded(module.BuiltIn(spv::BuiltIn::SampleMask)),
          "the sample mask is declared and read");
}

void Lod() {
    // TMML.LOD R0, R4, 0x8, 2D, 0x3
    constexpr uint64_t word{0xDF58000000000000ULL | PT | uint64_t{4} << 8 | uint64_t{0xFF} << 20 | uint64_t{2} << 28 |
                       uint64_t{3} << 31 | uint64_t{8} << 36};
    Translation fragment{Stage::Fragment};
    fragment.Run(&TranslatorVisitor::TMML, word);
    Check(fragment.Count(IR::Opcode::BindlessImageQueryLod) +
                  fragment.Count(IR::Opcode::BoundImageQueryLod) +
                  fragment.Count(IR::Opcode::ImageQueryLod) ==
              1,
          "TMML in a fragment shader queries the level");
    for (const Stage stage : {Stage::VertexB, Stage::Compute, Stage::Geometry}) {
        Translation t{stage};
        t.Run(&TranslatorVisitor::TMML, word);
        size_t zeros{};
        for (const IR::Inst& inst : t.block.Instructions()) {
            zeros += inst.GetOpcode() == IR::Opcode::SetRegister && inst.Arg(1).IsImmediate() &&
                     inst.Arg(1).U32() == 0;
        }
        Check(zeros == 2 && t.Count(IR::Opcode::BindlessImageQueryLod) == 0 &&
                  t.Count(IR::Opcode::BoundImageQueryLod) == 0,
              "TMML in stage " + std::to_string(static_cast<int>(stage)) + " reads zero");
    }
}

constexpr uint64_t LDC{0xEF90000000000000ULL};
constexpr uint64_t ConstantLoad(uint64_t dest, uint64_t src, uint64_t index, uint64_t offset, bool segmented = false) {
    return LDC | PT | dest | src << 8 | offset << 20 | index << 36 |
           (segmented ? uint64_t{2} << 44 : 0) | uint64_t{4} << 48;
}

void ConstantBuffers() {
    constexpr uint32_t limit{Shader::Info::MAX_CBUFS};
    for (const uint32_t index : {0U, limit - 1, limit, 31U}) {
        Translation t{Stage::Compute};
        const bool refused{!Refusal([&] {
                                t.Run(&TranslatorVisitor::LDC, ConstantLoad(1, 0xFF, index, 16));
                            }).empty()};
        Check(refused == (index >= limit), "LDC from buffer " + std::to_string(index));
    }
    // In segmented mode the index comes from the register, known after constant propagation
    for (const uint32_t index : {limit - 1, limit, 0xFFFFU}) {
        Translation t{Stage::Compute};
        const bool refused{!Refusal([&] {
                                {
                                    TranslatorVisitor visitor{t.env, t.block};
                                    visitor.LDC(ConstantLoad(1, 0xFF, 0, 0));
                                }
                                Shader::ObjectPool<IR::Inst> pool{64};
                                IR::Block block{pool};
                                IR::IREmitter ir{block};
                                (void)ir.GetCbuf(ir.BitFieldExtract(ir.Imm32(index << 16),
                                                                    ir.Imm32(16), ir.Imm32(16)),
                                                 ir.Imm32(0));
                                IR::Program program{};
                                program.stage = Stage::Compute;
                                program.blocks = {&block};
                                program.post_order_blocks = {&block};
                                Shader::Optimization::ConstantPropagationPass(t.env, program);
                            }).empty()};
        Check(refused == (index >= limit), "segmented LDC from buffer " + std::to_string(index));
    }
    // An indirect branch table
    for (const uint32_t index : {limit - 1, 31U}) {
        // IMNMX R3, R4, 5; SHL R2, R3, 2; LDC R1, c[index][R2 + 0x20]; BRX R1
        const std::vector<uint64_t> program{
            0x3820000000000000ULL | PT | 3 | uint64_t{4} << 8 | uint64_t{5} << 20 | uint64_t{7} << 39,
            0x3848000000000000ULL | PT | 2 | uint64_t{3} << 8 | uint64_t{2} << 20,
            ConstantLoad(1, 2, index, 0x20),
            0xE250000000000000ULL | PT | uint64_t{1} << 8 | 0xF,
        };
        Environment env{Stage::Compute, program};
        (void)Refusal([&] {
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
            Shader::Maxwell::Flow::CFG cfg{env, flow_blocks, env.StartAddress()};
        });
        Check(env.highest_cbuf == (index < limit ? index : 0),
              "branch table in buffer " + std::to_string(index) + " read buffer " +
                  std::to_string(env.highest_cbuf));
    }
    // The buffer with the texture handles is a guest register
    for (const uint32_t index : {2U, limit, 0xFFFFFFFFU}) {
        Translation t{Stage::Fragment};
        t.env.bound_buffer = index;
        IR::IREmitter ir{t.block};
        (void)ir.ImageQueryDimension(ir.Imm32(0x40), ir.Imm32(0), ir.Imm1(false));
        Shader::HostTranslateInfo host{};
        host.support_separate_sampler = true;
        const bool refused{!Refusal([&] {
                                Shader::Optimization::TexturePass(t.env, t.program, host);
                            }).empty()};
        Check(refused == (index >= limit), "texture handles in buffer " + std::to_string(index));
    }
}
} // Anonymous namespace

int main(int argc, char** argv) {
    const std::string_view only{argc > 1 ? argv[1] : ""};
    const std::array<std::pair<std::string_view, void (*)()>, 6> sections{{
        {"demote", Demote},
        {"overflow", Overflow},
        {"invocation", Invocation},
        {"coverage", Coverage},
        {"lod", Lod},
        {"cbuf", ConstantBuffers},
    }};
    for (const auto& [name, run] : sections) {
        if (!only.empty() && only != name) {
            continue;
        }
        try {
            run();
        } catch (const std::exception& e) {
            Check(false, std::string{name} + " threw " + e.what());
        }
    }
    if (failures != 0) {
        std::printf("%u checks failed\n", failures);
        return 1;
    }
    std::puts("ok");
    return 0;
}
