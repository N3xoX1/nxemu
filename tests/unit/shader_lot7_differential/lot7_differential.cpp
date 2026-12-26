// SPDX-License-Identifier: GPL-2.0-or-later
// Lot 7 differential & analysis unit tests:
// - Generation-checked DominatorTree reuse & strict CFG invalidation; both ways of building it
//   compared with brute-force dominators on random control flow
// - Flat SsaRewritePass: random programs (loops, unreachable predecessors, preds, flags, high regs,
//   several goto vars) store the same values before and after the pass along random paths
// - Every pass between the two constant propagations reports the mutations it makes
// - Provable StorageBufferWriteRange bounds & conservative raw-pointer/overflow fallbacks; random
//   offset expressions never store outside of the range proven for them
// - Differential preservation of FP rounding modes, NaNs, signed zeros, denormals (FMZ),
//   subgroup operations/masks, and memory effects under ConstantPropagation + SsaCse + DCE.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/bit_cast.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/opcodes.h"
#include "yuzu_shader_recompiler/frontend/ir/post_order.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"

VideoSettings videoSettings{};

namespace {

unsigned g_failures{};

void Check(bool ok, const char* label) {
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", label);
    }
}

class NullEnvironment final : public Shader::Environment {
public:
    explicit NullEnvironment(Shader::Stage stage_ = Shader::Stage::Compute) {
        stage = stage_;
        start_address = 0;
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
        return {64, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
        return std::nullopt;
    }
    void Dump(uint64_t, uint64_t) override {}
};

size_t CountOpcode(const Shader::IR::Program& program, Shader::IR::Opcode op) {
    size_t count{};
    for (const Shader::IR::Block* const block : program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == op) {
                ++count;
            }
        }
    }
    return count;
}

void EmitWriteStorage32(Shader::IR::Block& block, const Shader::IR::U32& binding,
                        const Shader::IR::U32& offset, const Shader::IR::U32& value) {
    block.AppendNewInst(Shader::IR::Opcode::WriteStorage32, {binding, offset, value});
}

void EmitWriteStorage64(Shader::IR::Block& block, const Shader::IR::U32& binding,
                        const Shader::IR::U32& offset, const Shader::IR::Value& value) {
    block.AppendNewInst(Shader::IR::Opcode::WriteStorage64, {binding, offset, value});
}

void EmitWriteStorage128(Shader::IR::Block& block, const Shader::IR::U32& binding,
                         const Shader::IR::U32& offset, const Shader::IR::Value& value) {
    block.AppendNewInst(Shader::IR::Opcode::WriteStorage128, {binding, offset, value});
}

void EmitStorageAtomicIAdd32(Shader::IR::Block& block, const Shader::IR::U32& binding,
                             const Shader::IR::U32& offset, const Shader::IR::U32& value) {
    block.AppendNewInst(Shader::IR::Opcode::StorageAtomicIAdd32, {binding, offset, value});
}

void EmitStorageAtomicAddF32(Shader::IR::Block& block, const Shader::IR::U32& binding,
                             const Shader::IR::U32& offset, const Shader::IR::F32& value) {
    block.AppendNewInst(Shader::IR::Opcode::StorageAtomicAddF32, {binding, offset, value});
}

// -----------------------------------------------------------------------------
// 1. Generation-checked DominatorTree reuse & strict invalidation
// -----------------------------------------------------------------------------
void TestDominatorTreeGeneration() {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;

    Shader::IR::Block* const b0{block_pool.Create(inst_pool)};
    Shader::IR::Block* const b1{block_pool.Create(inst_pool)};
    Shader::IR::Block* const b2{block_pool.Create(inst_pool)};
    Shader::IR::Block* const b3{block_pool.Create(inst_pool)};
    b0->AddBranch(b1);
    b0->AddBranch(b2);
    b1->AddBranch(b3);
    b2->AddBranch(b3);

    // Post-order: b3, b2, b1, b0 -> RPO: b0(0), b1(1), b2(2), b3(3)
    program.blocks = {b0, b1, b2, b3};
    program.post_order_blocks = {b3, b2, b1, b0};

    const Shader::IR::DominatorTree& dom1{Shader::IR::GetDominatorTree(program)};
    Check(dom1.IsValid(program.cfg_generation), "domtree valid after first build");
    Check(dom1.rpo_blocks.size() == 4, "domtree rpo size == 4");
    Check(dom1.idom[0] == 0 && dom1.idom[1] == 0 && dom1.idom[2] == 0 && dom1.idom[3] == 0,
          "diamond immediate dominators all equal entry block 0");

    // Reuse without invalidation: a marker left in the cached tree survives, so nothing rebuilt it.
    // Changing instructions alone keeps the tree too.
    program.dominator_tree.idom[3] = 1;
    Check(Shader::IR::GetDominatorTree(program).idom[3] == 1, "domtree reused while valid");
    program.InvalidateIR();
    Check(Shader::IR::GetDominatorTree(program).idom[3] == 1, "domtree kept by InvalidateIR");

    // Mutate CFG: add b4 dominated by b3, invalidate CFG strictly.
    Shader::IR::Block* const b4{block_pool.Create(inst_pool)};
    b3->AddBranch(b4);
    program.blocks.push_back(b4);
    program.post_order_blocks = {b4, b3, b2, b1, b0};
    program.InvalidateCFG();
    Check(!program.dominator_tree.IsValid(program.cfg_generation),
          "domtree strictly invalidated after InvalidateCFG");

    const Shader::IR::DominatorTree& dom3{Shader::IR::GetDominatorTree(program)};
    Check(dom3.IsValid(program.cfg_generation), "domtree valid after rebuild");
    Check(dom3.rpo_blocks.size() == 5, "domtree rpo size == 5 after CFG mutation");
    Check(dom3.idom[4] == 3, "new block b4 dominated by b3");
    Check(dom3.idom[3] == 0, "InvalidateCFG rebuilds the whole tree");
}

// -----------------------------------------------------------------------------
// Random control flow shared by the dominator tree and SSA tests
// -----------------------------------------------------------------------------
struct Random {
    uint32_t state;

    explicit Random(uint32_t seed) : state{seed * 2654435761u + 1u} {}

    uint32_t Next() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
    uint32_t Below(uint32_t limit) {
        return (Next() >> 8) % limit;
    }
};

struct RandomFlow {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    std::vector<std::vector<uint32_t>> successors;

    // Any block may branch to any other one but the entry: loops, irreducible flow and blocks
    // nothing reaches (which still are predecessors of the ones they branch to).
    explicit RandomFlow(Random& random) {
        program.stage = Shader::Stage::Compute;
        const uint32_t count{3u + random.Below(12u)};
        for (uint32_t i = 0; i < count; ++i) {
            program.blocks.push_back(block_pool.Create(inst_pool));
            program.blocks.back()->SetOrder(i);
        }
        successors.resize(count);
        for (uint32_t i = 0; i + 1u < count; ++i) {
            const uint32_t first{random.Below(3u) == 0u ? 1u + random.Below(count - 1u) : i + 1u};
            successors[i].push_back(first);
            const uint32_t second{1u + random.Below(count - 1u)};
            if (random.Below(3u) != 0u && second != first) {
                successors[i].push_back(second);
            }
        }
        for (uint32_t i = 0; i < count; ++i) {
            for (const uint32_t next : successors[i]) {
                program.blocks[i]->AddBranch(program.blocks[next]);
            }
        }
        Shader::IR::AbstractSyntaxNode root{};
        root.type = Shader::IR::AbstractSyntaxNode::Type::Block;
        root.data.block = program.blocks.front();
        program.post_order_blocks = Shader::IR::PostOrder(root);
    }

    // The same edges, the way translated programs describe them
    void AddSyntaxList() {
        using Node = Shader::IR::AbstractSyntaxNode;
        for (size_t i = 0; i < successors.size(); ++i) {
            Node& block{program.syntax_list.emplace_back()};
            block.type = Node::Type::Block;
            block.data.block = program.blocks[i];
            Node& end{program.syntax_list.emplace_back()};
            if (successors[i].empty()) {
                end.type = Node::Type::Return;
            } else if (successors[i].size() == 1) {
                end.type = Node::Type::EndIf;
                end.data.end_if.merge = program.blocks[successors[i][0]];
            } else {
                end.type = Node::Type::If;
                end.data.if_node.body = program.blocks[successors[i][0]];
                end.data.if_node.merge = program.blocks[successors[i][1]];
            }
        }
    }

    // Blocks the entry reaches without going through `removed`
    std::vector<bool> Reachable(uint32_t removed) const {
        std::vector<bool> seen(successors.size());
        std::vector<uint32_t> work;
        if (removed != 0u) {
            work.push_back(0u);
            seen[0] = true;
        }
        while (!work.empty()) {
            const uint32_t block{work.back()};
            work.pop_back();
            for (const uint32_t next : successors[block]) {
                if (next != removed && !seen[next]) {
                    seen[next] = true;
                    work.push_back(next);
                }
            }
        }
        return seen;
    }
};

void TestDominatorTreeAgainstBruteForce() {
    for (uint32_t seed = 0; seed < 400; ++seed) {
        for (const bool use_syntax_list : {false, true}) {
            Random random{seed};
            RandomFlow flow{random};
            if (use_syntax_list) {
                flow.AddSyntaxList();
            }
            const Shader::IR::DominatorTree& tree{Shader::IR::GetDominatorTree(flow.program)};
            const uint32_t count{static_cast<uint32_t>(flow.successors.size())};
            const std::vector<bool> reachable{flow.Reachable(~0u)};
            const std::string label{"random flow " + std::to_string(seed) +
                                    (use_syntax_list ? " (syntax list): " : " (post order): ")};

            const size_t num_reachable{
                static_cast<size_t>(std::count(reachable.begin(), reachable.end(), true))};
            if (tree.rpo_blocks.size() != num_reachable || tree.idom.size() != num_reachable) {
                Check(false, (label + "tree holds every reachable block").c_str());
                continue;
            }
            // GetOrder() is the block's index in program.blocks
            bool same{true};
            for (uint32_t dominator = 0; dominator < count; ++dominator) {
                const std::vector<bool> without{flow.Reachable(dominator)};
                for (uint32_t i = 0; i < tree.rpo_blocks.size(); ++i) {
                    uint32_t walk{i};
                    bool in_chain{tree.rpo_blocks[walk]->GetOrder() == dominator};
                    while (walk != 0u && !in_chain) {
                        walk = tree.idom[walk];
                        in_chain = tree.rpo_blocks[walk]->GetOrder() == dominator;
                    }
                    same &= in_chain == !without[tree.rpo_blocks[i]->GetOrder()];
                }
            }
            Check(same, (label + "dominators match the brute force ones").c_str());

            size_t num_children{};
            bool children_match{tree.roots == std::vector<uint32_t>{0u}};
            for (uint32_t i = 0; i < tree.rpo_blocks.size(); ++i) {
                for (uint32_t c = tree.dom_child_offsets[i]; c < tree.dom_child_offsets[i + 1u]; ++c) {
                    children_match &= tree.idom[tree.dom_child_indices[c]] == i;
                    ++num_children;
                }
            }
            Check(children_match && num_children + 1u == num_reachable,
                  (label + "children list every block once under its dominator").c_str());
        }
    }
}

// Past the size the arrays shared between programs are kept at
void TestDominatorTreeOfLongProgram() {
    for (const uint32_t count : {20000u, 3u, 20000u}) {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        for (uint32_t i = 0; i < count; ++i) {
            program.blocks.push_back(block_pool.Create(inst_pool));
            Shader::IR::AbstractSyntaxNode& node{program.syntax_list.emplace_back()};
            node.type = Shader::IR::AbstractSyntaxNode::Type::Block;
            node.data.block = program.blocks.back();
        }
        const Shader::IR::DominatorTree& tree{Shader::IR::GetDominatorTree(program)};
        bool is_chain{tree.idom.size() == count};
        for (uint32_t i = 1; is_chain && i < count; ++i) {
            is_chain = tree.idom[i] == i - 1u && tree.rpo_blocks[i] == program.blocks[i];
        }
        Check(is_chain, "each block of a long program is dominated by the previous one");
    }
}

// -----------------------------------------------------------------------------
// Interpreter for the few opcodes the generated programs use. It runs a program before the SSA
// rewrite (register state) as well as after it (phis), and records its storage writes.
// -----------------------------------------------------------------------------
struct StorageWrite {
    uint32_t offset;
    uint32_t width;
    uint32_t value;

    bool operator==(const StorageWrite&) const = default;
};

class Interpreter {
public:
    explicit Interpreter(std::function<uint32_t(uint32_t)> read_cbuf_) : read_cbuf{std::move(read_cbuf_)} {}

    void Run(const Shader::IR::Block* block) {
        // Phis read their operands together, before any of them changes
        std::vector<std::pair<const Shader::IR::Inst*, uint32_t>> phis;
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != Shader::IR::Opcode::Phi) {
                continue;
            }
            bool found{false};
            for (size_t i = 0; i < inst.NumArgs(); ++i) {
                if (inst.PhiBlock(i) == previous) {
                    phis.emplace_back(&inst, Read(inst.Arg(i)));
                    found = true;
                }
            }
            if (!found) {
                throw std::logic_error("phi without an operand for the edge taken");
            }
        }
        for (const std::pair<const Shader::IR::Inst*, uint32_t>& phi : phis) {
            values[phi.first] = phi.second;
        }
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            Execute(inst);
        }
        previous = block;
    }

    std::vector<StorageWrite> writes;

private:
    uint32_t Read(const Shader::IR::Value& raw) const {
        const Shader::IR::Value value{raw.Resolve()};
        if (value.IsImmediate()) {
            return value.Type() == Shader::IR::Type::U1 ? static_cast<uint32_t>(value.U1())
                                                        : value.U32();
        }
        return values.at(value.Inst());
    }

    void Execute(const Shader::IR::Inst& inst) {
        using Shader::IR::Opcode;
        const Opcode op{inst.GetOpcode()};
        const auto arg = [&](size_t index) { return Read(inst.Arg(index)); };
        switch (op) {
        case Opcode::Phi:
        case Opcode::Identity:
        case Opcode::Void:
        case Opcode::CompositeConstructU32x2:
        case Opcode::CompositeConstructU32x4:
            break;
        // Undefined values only reach a store through paths the generator never makes
        case Opcode::UndefU1:
        case Opcode::UndefU32:
            values[&inst] = 0xDEADu;
            break;
        case Opcode::SetRegister:
            state[{op, static_cast<uint32_t>(inst.Arg(0).Reg())}] = arg(1);
            break;
        case Opcode::GetRegister:
            values[&inst] = state.at({Opcode::SetRegister, static_cast<uint32_t>(inst.Arg(0).Reg())});
            break;
        case Opcode::SetPred:
            state[{op, static_cast<uint32_t>(inst.Arg(0).Pred())}] = arg(1);
            break;
        case Opcode::GetPred:
            values[&inst] = state.at({Opcode::SetPred, static_cast<uint32_t>(inst.Arg(0).Pred())});
            break;
        case Opcode::SetGotoVariable:
            state[{op, arg(0)}] = arg(1);
            break;
        case Opcode::GetGotoVariable:
            values[&inst] = state.at({Opcode::SetGotoVariable, arg(0)});
            break;
        case Opcode::SetIndirectBranchVariable:
        case Opcode::SetZFlag:
        case Opcode::SetSFlag:
        case Opcode::SetCFlag:
        case Opcode::SetOFlag:
            state[{op, 0u}] = arg(0);
            break;
        case Opcode::GetIndirectBranchVariable:
            values[&inst] = state.at({Opcode::SetIndirectBranchVariable, 0u});
            break;
        case Opcode::GetZFlag:
            values[&inst] = state.at({Opcode::SetZFlag, 0u});
            break;
        case Opcode::GetSFlag:
            values[&inst] = state.at({Opcode::SetSFlag, 0u});
            break;
        case Opcode::GetCFlag:
            values[&inst] = state.at({Opcode::SetCFlag, 0u});
            break;
        case Opcode::GetOFlag:
            values[&inst] = state.at({Opcode::SetOFlag, 0u});
            break;
        case Opcode::GetCbufU32:
            values[&inst] = read_cbuf(arg(1));
            break;
        case Opcode::SelectU32:
            values[&inst] = arg(0) != 0u ? arg(1) : arg(2);
            break;
        case Opcode::ULessThan:
            values[&inst] = static_cast<uint32_t>(arg(0) < arg(1));
            break;
        case Opcode::IAdd32:
            values[&inst] = arg(0) + arg(1);
            break;
        case Opcode::ISub32:
            values[&inst] = arg(0) - arg(1);
            break;
        case Opcode::IMul32:
            values[&inst] = arg(0) * arg(1);
            break;
        case Opcode::BitwiseAnd32:
            values[&inst] = arg(0) & arg(1);
            break;
        case Opcode::UMin32:
            values[&inst] = std::min(arg(0), arg(1));
            break;
        // SPIR-V leaves both undefined when out of range. Take what hosts are known to do: shift by
        // the low five bits, and the order the workaround for broken clamps applies.
        case Opcode::ShiftLeftLogical32:
            values[&inst] = arg(0) << (arg(1) & 31u);
            break;
        case Opcode::ShiftRightLogical32:
            values[&inst] = arg(0) >> (arg(1) & 31u);
            break;
        case Opcode::UClamp32:
            values[&inst] = std::max(std::min(arg(0), arg(2)), arg(1));
            break;
        case Opcode::BitFieldUExtract:
            values[&inst] = static_cast<uint32_t>((uint64_t{arg(0)} >> arg(1)) & ((uint64_t{1} << arg(2)) - 1u));
            break;
        case Opcode::WriteStorageU8:
            writes.push_back({arg(1), 1u, arg(2)});
            break;
        case Opcode::WriteStorageU16:
            writes.push_back({arg(1), 2u, arg(2)});
            break;
        case Opcode::WriteStorage32:
            writes.push_back({arg(1), 4u, arg(2)});
            break;
        case Opcode::WriteStorage64:
            writes.push_back({arg(1), 8u, 0u});
            break;
        case Opcode::WriteStorage128:
            writes.push_back({arg(1), 16u, 0u});
            break;
        default:
            throw std::logic_error("opcode the interpreter does not know");
        }
    }

    std::function<uint32_t(uint32_t)> read_cbuf;
    std::map<const Shader::IR::Inst*, uint32_t> values;
    std::map<std::pair<Shader::IR::Opcode, uint32_t>, uint32_t> state;
    const Shader::IR::Block* previous{};
};

// -----------------------------------------------------------------------------
// 2. Flat SsaRewritePass parity (diamond + loop + preds + flags + high regs + goto)
// -----------------------------------------------------------------------------
void TestSsaRewriteParity() {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    program.stage = Shader::Stage::Compute;

    Shader::IR::Block* const entry{block_pool.Create(inst_pool)};
    Shader::IR::Block* const left{block_pool.Create(inst_pool)};
    Shader::IR::Block* const right{block_pool.Create(inst_pool)};
    Shader::IR::Block* const merge{block_pool.Create(inst_pool)};
    entry->SetOrder(0);
    left->SetOrder(1);
    right->SetOrder(2);
    merge->SetOrder(3);

    entry->AddBranch(left);
    entry->AddBranch(right);
    left->AddBranch(merge);
    right->AddBranch(merge);

    {
        Shader::IR::IREmitter ir{*entry};
        ir.Prologue();
        ir.SetReg(Shader::IR::Reg::R200, ir.Imm32(10u));
        ir.SetPred(Shader::IR::Pred::P3, ir.Imm1(true));
        ir.SetZFlag(ir.Imm1(false));
        ir.SetGotoVariable(0u, ir.Imm1(false));
    }
    {
        Shader::IR::IREmitter ir{*left};
        ir.SetReg(Shader::IR::Reg::R200, ir.Imm32(20u));
        ir.SetPred(Shader::IR::Pred::P3, ir.Imm1(false));
        ir.SetZFlag(ir.Imm1(true));
        ir.SetGotoVariable(0u, ir.Imm1(true));
    }
    {
        Shader::IR::IREmitter ir{*right};
        ir.SetReg(Shader::IR::Reg::R200, ir.Imm32(30u));
    }
    {
        Shader::IR::IREmitter ir{*merge};
        const Shader::IR::U32 r{ir.GetReg(Shader::IR::Reg::R200)};
        const Shader::IR::U1 p{ir.GetPred(Shader::IR::Pred::P3)};
        const Shader::IR::U1 z{ir.GetZFlag()};
        const Shader::IR::U1 g{ir.GetGotoVariable(0u)};
        const Shader::IR::U32 sel{ir.Select(ir.LogicalOr(ir.LogicalOr(p, z), g), r, ir.Imm32(0u))};
        EmitWriteStorage32(*merge, ir.Imm32(0u), ir.Imm32(0u), sel);
        ir.Epilogue();
    }

    program.blocks = {entry, left, right, merge};
    program.post_order_blocks = {merge, right, left, entry};

    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::DeadCodeEliminationPass(program);

    Check(CountOpcode(program, Shader::IR::Opcode::Phi) == 4,
          "SSA rewrite inserts 4 non-trivial phis (R200, P3, ZFlag, Goto0)");
    Check(CountOpcode(program, Shader::IR::Opcode::GetRegister) == 0,
          "SSA rewrite eliminates GetRegister");
    Check(CountOpcode(program, Shader::IR::Opcode::GetPred) == 0, "SSA rewrite eliminates GetPred");
    Check(CountOpcode(program, Shader::IR::Opcode::GetZFlag) == 0,
          "SSA rewrite eliminates GetZFlag");
    Check(CountOpcode(program, Shader::IR::Opcode::GetGotoVariable) == 0,
          "SSA rewrite eliminates GetGotoVariable");
}

// One variable of each kind the pass keeps in its tables, then as many goto variables as asked for.
// Goto ids are neither dense nor met in increasing order.
constexpr uint32_t kNumVariableKinds{12};

void SetVariable(Shader::IR::IREmitter& ir, uint32_t variable, uint32_t value) {
    const Shader::IR::U1 bit{ir.Imm1((value & 1u) != 0u)};
    switch (variable) {
    case 0:
        return ir.SetReg(Shader::IR::Reg::R0, ir.Imm32(value));
    case 1:
        return ir.SetReg(Shader::IR::Reg::R7, ir.Imm32(value));
    case 2:
        return ir.SetReg(Shader::IR::Reg::R254, ir.Imm32(value));
    case 3:
        return ir.SetPred(Shader::IR::Pred::P0, bit);
    case 4:
        return ir.SetPred(Shader::IR::Pred::P6, bit);
    case 5:
        return ir.SetZFlag(bit);
    case 6:
        return ir.SetSFlag(bit);
    case 7:
        return ir.SetCFlag(bit);
    case 8:
        return ir.SetOFlag(bit);
    case 9:
        return ir.SetIndirectBranchVariable(ir.Imm32(value));
    case 10:
        return ir.SetGotoVariable(9u, bit);
    case 11:
        return ir.SetGotoVariable(2u, bit);
    default:
        return ir.SetGotoVariable(5000u - variable * 7u, bit);
    }
}

Shader::IR::U32 GetVariable(Shader::IR::IREmitter& ir, uint32_t variable) {
    const auto word = [&](const Shader::IR::U1& bit) {
        return Shader::IR::U32{ir.Select(bit, ir.Imm32(1u), ir.Imm32(0u))};
    };
    switch (variable) {
    case 0:
        return ir.GetReg(Shader::IR::Reg::R0);
    case 1:
        return ir.GetReg(Shader::IR::Reg::R7);
    case 2:
        return ir.GetReg(Shader::IR::Reg::R254);
    case 3:
        return word(ir.GetPred(Shader::IR::Pred::P0));
    case 4:
        return word(ir.GetPred(Shader::IR::Pred::P6));
    case 5:
        return word(ir.GetZFlag());
    case 6:
        return word(ir.GetSFlag());
    case 7:
        return word(ir.GetCFlag());
    case 8:
        return word(ir.GetOFlag());
    case 9:
        return ir.GetIndirectBranchVariable();
    case 10:
        return word(ir.GetGotoVariable(9u));
    case 11:
        return word(ir.GetGotoVariable(2u));
    default:
        return word(ir.GetGotoVariable(5000u - variable * 7u));
    }
}

std::vector<StorageWrite> RunRandomPath(const RandomFlow& flow, uint32_t path_seed) {
    Random random{path_seed};
    Interpreter interpreter{[](uint32_t) { return 0u; }};
    uint32_t block{0u};
    for (uint32_t step = 0; step < 64u; ++step) {
        interpreter.Run(flow.program.blocks[block]);
        const std::vector<uint32_t>& next{flow.successors[block]};
        if (next.empty()) {
            break;
        }
        block = next[random.Below(static_cast<uint32_t>(next.size()))];
    }
    return interpreter.writes;
}

// Blocks that branch back to one the pass visits before them, whose definitions their loop's header
// cannot read before they are visited.
std::vector<bool> LoopBackBlocks(const RandomFlow& flow) {
    const size_t count{flow.successors.size()};
    std::vector<size_t> visit_order(count, count);
    for (size_t i = 0; i < flow.program.post_order_blocks.size(); ++i) {
        visit_order[flow.program.post_order_blocks[i]->GetOrder()] =
            flow.program.post_order_blocks.size() - i;
    }
    std::vector<bool> loops_back(count);
    for (size_t i = 0; i < count; ++i) {
        for (const uint32_t next : flow.successors[i]) {
            loops_back[i] = loops_back[i] || visit_order[next] < visit_order[i];
        }
    }
    return loops_back;
}

void TestSsaRewriteAgainstRegisters(uint32_t num_seeds, uint32_t num_variables, uint32_t max_operations) {
    constexpr uint32_t num_paths{8};
    size_t num_phis{};
    size_t num_loops{};
    size_t num_unreachable_predecessors{};
    for (uint32_t seed = 0; seed < num_seeds; ++seed) {
        Random random{seed};
        RandomFlow flow{random};
        const std::vector<bool> loops_back{LoopBackBlocks(flow)};
        for (uint32_t i = 0; i < flow.program.blocks.size(); ++i) {
            Shader::IR::Block& block{*flow.program.blocks[i]};
            Shader::IR::IREmitter ir{block};
            if (i == 0u) {
                for (uint32_t variable = 0; variable < num_variables; ++variable) {
                    SetVariable(ir, variable, random.Next());
                }
            }
            const uint32_t num_operations{random.Below(max_operations)};
            for (uint32_t operation = 0; operation < num_operations; ++operation) {
                const uint32_t variable{random.Below(num_variables)};
                if (random.Below(2u) == 0u) {
                    SetVariable(ir, variable, random.Next());
                } else {
                    EmitWriteStorage32(block, ir.Imm32(0u), ir.Imm32(variable * 4u),
                                       GetVariable(ir, variable));
                }
            }
        }
        const std::vector<bool> reachable{flow.Reachable(~0u)};
        for (uint32_t i = 0; i < flow.successors.size(); ++i) {
            num_loops += reachable[i] && loops_back[i];
            for (const uint32_t next : flow.successors[i]) {
                num_unreachable_predecessors += !reachable[i] && reachable[next];
            }
        }
        std::vector<std::vector<StorageWrite>> expected;
        for (uint32_t path = 0; path < num_paths; ++path) {
            expected.push_back(RunRandomPath(flow, path));
        }
        // Leaves another numbering in the blocks, as an earlier analysis would
        (void)Shader::IR::GetDominatorTree(flow.program);

        const std::string label{"random program " + std::to_string(seed)};
        try {
            Shader::Optimization::SsaRewritePass(flow.program);
            Shader::Optimization::DeadCodeEliminationPass(flow.program);
            num_phis += CountOpcode(flow.program, Shader::IR::Opcode::Phi);
            for (uint32_t path = 0; path < num_paths; ++path) {
                Check(RunRandomPath(flow, path) == expected[path],
                      (label + ": SSA form stores the values of the registers").c_str());
            }
        } catch (const std::exception& exception) {
            Check(false, (label + ": " + exception.what()).c_str());
        }
    }
    Check(num_phis > num_seeds, "random programs need phis");
    Check(num_loops > num_seeds / 3u, "random programs have loops");
    Check(num_unreachable_predecessors > num_seeds / 12u,
          "random programs have unreachable predecessors");
}

// A loop whose last block writes the variable its header reads: the header has to see that write
void TestSsaRewriteLoopEndWrites() {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    program.stage = Shader::Stage::Compute;
    for (uint32_t i = 0; i < 4u; ++i) {
        program.blocks.push_back(block_pool.Create(inst_pool));
        program.blocks.back()->SetOrder(i);
    }
    Shader::IR::Block* const entry{program.blocks[0]};
    Shader::IR::Block* const header{program.blocks[1]};
    Shader::IR::Block* const latch{program.blocks[2]};
    Shader::IR::Block* const end{program.blocks[3]};
    entry->AddBranch(header);
    header->AddBranch(latch);
    latch->AddBranch(header);
    latch->AddBranch(end);
    program.post_order_blocks = {end, latch, header, entry};
    const Shader::IR::Reg kept{Shader::IR::Reg::R1};
    {
        Shader::IR::IREmitter ir{*entry};
        ir.SetReg(Shader::IR::Reg::R0, ir.Imm32(0u));
        ir.SetReg(kept, ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u)));
    }
    {
        Shader::IR::IREmitter ir{*header};
        EmitWriteStorage32(*header, ir.Imm32(0u), ir.Imm32(0u), ir.GetReg(Shader::IR::Reg::R0));
        EmitWriteStorage32(*header, ir.Imm32(0u), ir.Imm32(4u), ir.GetReg(kept));
    }
    {
        Shader::IR::IREmitter ir{*latch};
        ir.SetReg(Shader::IR::Reg::R0,
                  Shader::IR::U32{ir.IAdd(ir.GetReg(Shader::IR::Reg::R0), ir.Imm32(1u))});
    }
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::DeadCodeEliminationPass(program);
    Interpreter interpreter{[](uint32_t) { return 77u; }};
    for (const uint32_t block : {0u, 1u, 2u, 1u, 2u, 1u, 2u, 3u}) {
        interpreter.Run(program.blocks[block]);
    }
    const std::vector<StorageWrite> expected{{0u, 4u, 0u},  {4u, 4u, 77u}, {0u, 4u, 1u},
                                             {4u, 4u, 77u}, {0u, 4u, 2u},  {4u, 4u, 77u}};
    Check(interpreter.writes == expected, "a loop header reads what the end of the loop writes");
    Check(CountOpcode(program, Shader::IR::Opcode::Phi) == 1,
          "a register the loop does not write needs no phi");
}

// A register read in the inner of two loops that never write it: no phi may remain
void TestSsaRewriteNestedLoops() {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    program.stage = Shader::Stage::Compute;
    for (uint32_t i = 0; i < 4u; ++i) {
        program.blocks.push_back(block_pool.Create(inst_pool));
    }
    Shader::IR::Block* const entry{program.blocks[0]};
    Shader::IR::Block* const outer{program.blocks[1]};
    Shader::IR::Block* const inner{program.blocks[2]};
    Shader::IR::Block* const outer_end{program.blocks[3]};
    entry->AddBranch(outer);
    outer->AddBranch(inner);
    inner->AddBranch(inner);
    inner->AddBranch(outer_end);
    outer_end->AddBranch(outer);
    program.post_order_blocks = {outer_end, inner, outer, entry};
    Shader::IR::IREmitter entry_ir{*entry};
    entry_ir.SetReg(Shader::IR::Reg::R1,
                    entry_ir.GetCbuf(entry_ir.Imm32(0u), entry_ir.Imm32(0u)));
    Shader::IR::IREmitter inner_ir{*inner};
    EmitWriteStorage32(*inner, inner_ir.Imm32(0u), inner_ir.Imm32(0u),
                       inner_ir.GetReg(Shader::IR::Reg::R1));
    Shader::Optimization::SsaRewritePass(program);
    Check(CountOpcode(program, Shader::IR::Opcode::Phi) == 0,
          "a register no loop writes needs no phi in nested loops");
}

// The order goto variables are met in must not decide the order of their phis
void TestSsaRewriteGotoOrder() {
    std::array<std::vector<bool>, 2> phi_orders;
    for (const bool reversed : {false, true}) {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        for (uint32_t i = 0; i < 5u; ++i) {
            program.blocks.push_back(block_pool.Create(inst_pool));
        }
        Shader::IR::Block* const entry{program.blocks[0]};
        Shader::IR::Block* const outer{program.blocks[1]};
        Shader::IR::Block* const inner{program.blocks[2]};
        Shader::IR::Block* const inner_end{program.blocks[3]};
        Shader::IR::Block* const outer_end{program.blocks[4]};
        entry->AddBranch(outer);
        outer->AddBranch(inner);
        inner->AddBranch(inner_end);
        inner_end->AddBranch(inner);
        inner_end->AddBranch(outer_end);
        outer_end->AddBranch(outer);
        program.post_order_blocks = {outer_end, inner_end, inner, outer, entry};
        {
            Shader::IR::IREmitter ir{*entry};
            ir.SetGotoVariable(reversed ? 9u : 2u, ir.Imm1(reversed));
            ir.SetGotoVariable(reversed ? 2u : 9u, ir.Imm1(!reversed));
        }
        Shader::IR::IREmitter inner_ir{*inner};
        for (const uint32_t id : {9u, 2u}) {
            EmitWriteStorage32(
                *inner, inner_ir.Imm32(0u), inner_ir.Imm32(id * 4u),
                Shader::IR::U32{inner_ir.Select(inner_ir.GetGotoVariable(id), inner_ir.Imm32(1u),
                                                inner_ir.Imm32(0u))});
        }
        for (Shader::IR::Block* const block : {inner_end, outer_end}) {
            Shader::IR::IREmitter ir{*block};
            const Shader::IR::U1 bit{
                ir.IEqual(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u)), ir.Imm32(3u))};
            ir.SetGotoVariable(9u, bit);
            ir.SetGotoVariable(2u, ir.LogicalNot(bit));
        }
        Shader::Optimization::SsaRewritePass(program);
        for (const Shader::IR::Inst& inst : outer->Instructions()) {
            for (size_t i = 0; inst.GetOpcode() == Shader::IR::Opcode::Phi && i < inst.NumArgs();
                 ++i) {
                if (inst.PhiBlock(i) == entry) {
                    phi_orders[reversed ? 1 : 0].push_back(inst.Arg(i).Resolve().U1());
                }
            }
        }
    }
    Check(phi_orders[0].size() == 2 && phi_orders[0] == phi_orders[1],
          "goto phis are ordered by id, not by the first use");
}

// -----------------------------------------------------------------------------
// Passes between the two constant propagations: any mutation must change ir_generation, or the
// second propagation is skipped on a program it has not seen
// -----------------------------------------------------------------------------
struct InstSnapshot {
    const Shader::IR::Inst* inst;
    Shader::IR::Opcode opcode;
    uint32_t flags;
    std::vector<Shader::IR::Value> args;

    bool operator==(const InstSnapshot&) const = default;
};

std::vector<InstSnapshot> Snapshot(const Shader::IR::Program& program) {
    std::vector<InstSnapshot> snapshot;
    for (const Shader::IR::Block* const block : program.post_order_blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            InstSnapshot& entry{snapshot.emplace_back(
                InstSnapshot{&inst, inst.GetOpcode(), inst.Flags<uint32_t>(), {}})};
            for (size_t i = 0; i < inst.NumArgs(); ++i) {
                entry.args.push_back(inst.Arg(i));
            }
        }
    }
    return snapshot;
}

void CheckGeneration(Shader::IR::Program& program, bool expect_mutation, const char* label,
                     const std::function<void()>& pass) {
    const std::vector<InstSnapshot> before{Snapshot(program)};
    const uint64_t generation{program.ir_generation};
    pass();
    const bool mutated{Snapshot(program) != before};
    Check(mutated == expect_mutation, (std::string{label} + ": pass changes the program").c_str());
    Check((program.ir_generation != generation) == mutated,
          (std::string{label} + ": generation follows the mutation").c_str());
}

void TestPassesReportMutations() {
    using Node = Shader::IR::AbstractSyntaxNode;
    Shader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_separate_sampler = true;

    // The only texture access is a fetch in a branch that can never run
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Fragment;
        for (uint32_t i = 0; i < 5u; ++i) {
            program.blocks.push_back(block_pool.Create(inst_pool));
        }
        Shader::IR::Block* const entry{program.blocks[0]};
        Shader::IR::Block* const inner{program.blocks[1]};
        Shader::IR::Block* const dead{program.blocks[2]};
        Shader::IR::Block* const merge{program.blocks[3]};
        Shader::IR::Block* const end{program.blocks[4]};
        program.post_order_blocks = {end, merge, dead, inner, entry};

        Shader::IR::IREmitter entry_ir{*entry};
        const Shader::IR::U1 below{
            entry_ir.ILessThan(entry_ir.GetCbuf(entry_ir.Imm32(3u), entry_ir.Imm32(4u)),
                               entry_ir.GetCbuf(entry_ir.Imm32(3u), entry_ir.Imm32(12u)), false)};
        Shader::IR::IREmitter inner_ir{*inner};
        const Shader::IR::U1 not_below{inner_ir.IGreaterThanEqual(
            inner_ir.GetCbuf(inner_ir.Imm32(3u), inner_ir.Imm32(4u)),
            inner_ir.GetCbuf(inner_ir.Imm32(3u), inner_ir.Imm32(12u)), false)};
        Shader::IR::IREmitter dead_ir{*dead};
        Shader::IR::TextureInstInfo flags{};
        flags.type.Assign(Shader::TextureType::Color2D);
        (void)dead_ir.ImageFetch(dead_ir.GetAttributeU32(Shader::IR::Attribute::Generic0X),
                                 dead_ir.CompositeConstruct(dead_ir.Imm32(0u), dead_ir.Imm32(0u)),
                                 {}, dead_ir.Imm32(0u), {}, flags);

        program.syntax_list = {
            {.data = {.block = entry}, .type = Node::Type::Block},
            {.data = {.if_node = {below, inner, end}}, .type = Node::Type::If},
            {.data = {.block = inner}, .type = Node::Type::Block},
            {.data = {.if_node = {not_below, dead, merge}}, .type = Node::Type::If},
            {.data = {.block = dead}, .type = Node::Type::Block},
            {.data = {.end_if = {merge}}, .type = Node::Type::EndIf},
            {.data = {.block = merge}, .type = Node::Type::Block},
            {.data = {.end_if = {end}}, .type = Node::Type::EndIf},
            {.data = {.block = end}, .type = Node::Type::Block},
        };
        NullEnvironment env{Shader::Stage::Fragment};
        CheckGeneration(program, true, "TexturePass drops a dead fetch",
                        [&] { Shader::Optimization::TexturePass(env, program, host); });
        CheckGeneration(program, false, "TexturePass without textures",
                        [&] { Shader::Optimization::TexturePass(env, program, host); });
    }

    for (const bool writes_position : {false, true}) {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::VertexB;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        ir.SetAttribute(writes_position ? Shader::IR::Attribute::PositionX
                                        : Shader::IR::Attribute::Generic0X,
                        ir.Imm32(1.0f), ir.Imm32(0u));
        program.blocks = {b};
        program.post_order_blocks = {b};
        NullEnvironment env{Shader::Stage::VertexB};
        CheckGeneration(program, writes_position, "PositionPass",
                        [&] { Shader::Optimization::PositionPass(env, program); });
    }

    for (const bool tracked : {false, true}) {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U64 address{tracked
                                          ? Shader::IR::U64{ir.PackUint2x32(ir.CompositeConstruct(
                                                ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0x650u)),
                                                ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0x654u))))}
                                          : ir.Imm64(uint64_t{0x1000})};
        ir.WriteGlobal32(address, ir.Imm32(1u));
        program.blocks = {b};
        program.post_order_blocks = {b};
        CheckGeneration(program, tracked, "GlobalMemoryToStorageBufferPass", [&] {
            Shader::Optimization::GlobalMemoryToStorageBufferPass(program, host);
        });
    }

    // The check debug builds run in place of a skipped constant propagation
    for (const bool changed : {false, true}) {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U32 x{ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u))};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.BitwiseAnd(x, ir.Imm32(7u)));
        program.blocks = {b};
        program.post_order_blocks = {b};
        NullEnvironment env{Shader::Stage::Compute};
        Shader::Optimization::ConstantPropagationPass(env, program);
        if (changed) {
            EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(4u),
                               Shader::IR::U32{ir.IAdd(ir.Imm32(1u), ir.Imm32(2u))});
        }
        Check(Shader::Optimization::VerifySkippedConstantPropagation(env, program) == changed,
              "skipping a constant propagation is reported only when it would change something");
    }

    for (const bool repeated : {false, true}) {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U32 x{ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u))};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.BitwiseAnd(x, ir.Imm32(7u)));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(4u),
                           ir.BitwiseAnd(x, ir.Imm32(repeated ? 7u : 15u)));
        program.blocks = {b};
        program.post_order_blocks = {b};
        CheckGeneration(program, repeated, "SsaCsePass",
                        [&] { Shader::Optimization::SsaCsePass(program); });
    }
}

// -----------------------------------------------------------------------------
// 3. Provable StorageBufferWriteRange bounds & conservative fallbacks
// -----------------------------------------------------------------------------
void TestStorageWriteBounds() {
    NullEnvironment env{Shader::Stage::Compute};

    // Case A: Constant writes [16, 40)
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {64, 1, 1};
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = 0x310,
            .count = 1,
            .is_written = true,
        });
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(16u), ir.Imm32(1u));
        EmitWriteStorage64(*b, ir.Imm32(0u), ir.Imm32(32u),
                           ir.CompositeConstruct(ir.Imm32(2u), ir.Imm32(3u)));
        program.blocks = {b};
        program.post_order_blocks = {b};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        const Shader::StorageBufferWriteRange& wr{
            program.info.storage_buffers_descriptors[0].write_range};
        Check(wr.bounded && wr.begin == 16u && wr.end == 40u,
              "constant storage writes prove [16, 40)");
    }

    // Case B: Masked + shifted dynamic offset ((x & 7) << 4) with WriteStorage128 -> [0, 128)
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {64, 1, 1};
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = 0x310,
            .count = 1,
            .is_written = true,
        });
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U32 dyn{ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u))};
        const Shader::IR::U32 off{
            ir.ShiftLeftLogical(ir.BitwiseAnd(dyn, ir.Imm32(7u)), ir.Imm32(4u))};
        const Shader::IR::Value val{
            ir.CompositeConstruct(ir.Imm32(1u), ir.Imm32(2u), ir.Imm32(3u), ir.Imm32(4u))};
        EmitWriteStorage128(*b, ir.Imm32(0u), off, val);
        program.blocks = {b};
        program.post_order_blocks = {b};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        const Shader::StorageBufferWriteRange& wr{
            program.info.storage_buffers_descriptors[0].write_range};
        Check(wr.bounded && wr.begin == 0u && wr.end == 128u,
              "masked+shifted WriteStorage128 proves [0, 128)");
    }

    // Case C: LocalInvocationId.x * 4 + 16 with workgroup_size.x = 64 -> [16, 272)
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {64, 1, 1};
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = 0x310,
            .count = 1,
            .is_written = true,
        });
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U32 tid{ir.CompositeExtract(ir.LocalInvocationId(), 0u)};
        const Shader::IR::U32 off{ir.IAdd(ir.IMul(tid, ir.Imm32(4u)), ir.Imm32(16u))};
        EmitWriteStorage32(*b, ir.Imm32(0u), off, ir.Imm32(42u));
        program.blocks = {b};
        program.post_order_blocks = {b};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        const Shader::StorageBufferWriteRange& wr{
            program.info.storage_buffers_descriptors[0].write_range};
        Check(wr.bounded && wr.begin == 16u && wr.end == 272u,
              "LocalInvocationId.x*4+16 proves [16, 272)");
    }

    // Case D: Wrap-around overflow -> conservative unbounded fallback
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {64, 1, 1};
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = 0x310,
            .count = 1,
            .is_written = true,
        });
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U32 dyn{ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u))};
        const Shader::IR::U32 off{
            ir.IAdd(ir.BitwiseAnd(dyn, ir.Imm32(0xFFu)), ir.Imm32(0xFFFFFFF0u))};
        EmitWriteStorage32(*b, ir.Imm32(0u), off, ir.Imm32(1u));
        program.blocks = {b};
        program.post_order_blocks = {b};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        Check(!program.info.storage_buffers_descriptors[0].write_range.bounded,
              "wrapping u32 offset falls back to conservative unbounded");
    }

    // Case E: Raw pointer write (WriteGlobal32) forces conservative unbounded on all SSBOs
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {64, 1, 1};
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = 0x310,
            .count = 1,
            .is_written = true,
        });
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.Imm32(1u));
        ir.WriteGlobal32(ir.Imm64(0x1000ull), ir.Imm32(2u));
        program.blocks = {b};
        program.post_order_blocks = {b};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        Check(!program.info.storage_buffers_descriptors[0].write_range.bounded,
              "raw global write forces conservative unbounded fallback");
    }
}

// A program with one storage buffer and one write to it, whose offset `make_offset` builds
struct BoundsFixture {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    Shader::IR::Block* block{block_pool.Create(inst_pool)};
    Shader::IR::IREmitter ir{*block};

    BoundsFixture() {
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {64, 1, 1};
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = 0,
            .cbuf_offset = 0x310,
            .count = 1,
            .is_written = true,
        });
        program.blocks = {block};
        program.post_order_blocks = {block};
    }

    Shader::IR::U32 Unknown() {
        return ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u));
    }

    Shader::IR::Inst& Phi() {
        Shader::IR::Inst& phi{*block->PrependNewInst(block->begin(), Shader::IR::Opcode::Phi)};
        phi.SetFlags(Shader::IR::Type::U32);
        return phi;
    }

    void Write(Shader::IR::Opcode opcode, const Shader::IR::U32& offset) {
        Shader::IR::Value value{ir.Imm32(1u)};
        if (opcode == Shader::IR::Opcode::WriteStorage64) {
            value = ir.CompositeConstruct(ir.Imm32(1u), ir.Imm32(2u));
        } else if (opcode == Shader::IR::Opcode::WriteStorage128) {
            value = ir.CompositeConstruct(ir.Imm32(1u), ir.Imm32(2u), ir.Imm32(3u), ir.Imm32(4u));
        }
        block->AppendNewInst(opcode, {ir.Imm32(0u), offset, value});
    }

    Shader::StorageBufferWriteRange Collect() {
        NullEnvironment env{Shader::Stage::Compute};
        Shader::Optimization::CollectShaderInfoPass(env, program);
        return program.info.storage_buffers_descriptors[0].write_range;
    }
};

void CheckRange(const Shader::StorageBufferWriteRange& range, uint32_t begin, uint32_t end,
                const char* label) {
    Check(range.bounded && range.begin == begin && range.end == end, label);
}

void TestStorageWriteBoundsPerOpcode() {
    using Shader::IR::Opcode;
    using Shader::IR::U32;
    using MakeOffset = std::function<U32(BoundsFixture&)>;
    const auto range = [](Opcode opcode, const MakeOffset& make_offset) {
        BoundsFixture fixture;
        fixture.Write(opcode, make_offset(fixture));
        return fixture.Collect();
    };
    const auto constant = [&](Opcode opcode, uint32_t offset) {
        return range(opcode, [offset](BoundsFixture& f) { return f.ir.Imm32(offset); });
    };

    // Backends index in elements of the access size: a misaligned store starts below its offset
    CheckRange(constant(Opcode::WriteStorage128, 8u), 0u, 24u, "128-bit store at 8 covers [0, 16)");
    CheckRange(constant(Opcode::WriteStorage64, 12u), 8u, 20u, "64-bit store at 12 covers [8, 16)");
    CheckRange(constant(Opcode::WriteStorage32, 6u), 4u, 10u, "32-bit store at 6 covers [4, 8)");
    CheckRange(constant(Opcode::WriteStorageU16, 3u), 2u, 5u, "16-bit store at 3 covers [2, 4)");
    CheckRange(constant(Opcode::WriteStorageU8, 3u), 3u, 4u, "8-bit store at 3 covers [3, 4)");
    CheckRange(constant(Opcode::StorageAtomicIAdd32, 20u), 20u, 24u, "atomics count as writes");

    CheckRange(range(Opcode::WriteStorage32,
                     [](BoundsFixture& f) { return f.ir.UMin(f.Unknown(), f.ir.Imm32(60u)); }),
               0u, 64u, "UMin bounds the offset");
    CheckRange(range(Opcode::WriteStorage32,
                     [](BoundsFixture& f) {
                         return f.ir.UClamp(f.Unknown(), f.ir.Imm32(16u), f.ir.Imm32(64u));
                     }),
               16u, 68u, "UClamp bounds the offset");
    CheckRange(range(Opcode::WriteStorage32,
                     [](BoundsFixture& f) {
                         return f.ir.BitFieldExtract(f.Unknown(), f.ir.Imm32(8u), f.ir.Imm32(4u),
                                                     false);
                     }),
               0u, 19u, "a bit field bounds the offset");
    CheckRange(range(Opcode::WriteStorage32,
                     [](BoundsFixture& f) {
                         return U32{f.ir.ShiftRightLogical(f.Unknown(), f.ir.Imm32(26u))};
                     }),
               0u, 67u, "a right shift bounds the offset");
    CheckRange(range(Opcode::WriteStorage32,
                     [](BoundsFixture& f) {
                         return U32{f.ir.ISub(f.ir.Imm32(100u),
                                              U32{f.ir.BitwiseAnd(f.Unknown(), f.ir.Imm32(28u))})};
                     }),
               72u, 104u, "a subtraction that cannot wrap is bounded");
    CheckRange(range(Opcode::WriteStorage32,
                     [](BoundsFixture& f) {
                         return U32{f.ir.Select(f.ir.ILessThan(f.Unknown(), f.ir.Imm32(5u), false),
                                                f.ir.Imm32(32u), f.ir.Imm32(80u))};
                     }),
               32u, 84u, "a select covers both of its values");

    // Guest address minus the aligned address of its buffer, both only known when the shader runs
    const auto rebase = [](uint32_t mask, uint32_t base_offset, auto make_index) {
        return [=](BoundsFixture& f) {
            const U32 address{f.ir.IAdd(f.Unknown(), make_index(f))};
            const U32 base{f.ir.GetCbuf(f.ir.Imm32(0u), f.ir.Imm32(base_offset))};
            return U32{f.ir.ISub(address, U32{f.ir.BitwiseAnd(base, f.ir.Imm32(mask))})};
        };
    };
    const auto small_index = [](BoundsFixture& f) {
        return U32{f.ir.BitwiseAnd(f.ir.GetCbuf(f.ir.Imm32(0u), f.ir.Imm32(8u)), f.ir.Imm32(63u))};
    };
    CheckRange(range(Opcode::WriteStorage32, rebase(~15u, 0u, small_index)), 0u, 82u,
               "an address relative to its aligned buffer is bounded by its index");
    CheckRange(range(Opcode::WriteStorage32, rebase(~0u, 0u, small_index)), 0u, 67u,
               "an address relative to its unaligned buffer is bounded by its index");
    CheckRange(range(Opcode::WriteStorage32, rebase(~15u, 0u,
                                                    [&](BoundsFixture& f) {
                                                        return U32{f.ir.IAdd(f.ir.Imm32(256u),
                                                                             small_index(f))};
                                                    })),
               256u, 338u, "every term added to the address counts");

    const std::array<std::pair<const char*, MakeOffset>, 15> unbounded{{
        {"an address relative to another buffer is unbounded", rebase(~15u, 4u, small_index)},
        {"an address minus bits that are not an aligned base is unbounded",
         rebase(~10u, 0u, small_index)},
        {"an unknown index is unbounded",
         rebase(~15u, 0u,
                [](BoundsFixture& f) { return f.ir.GetCbuf(f.ir.Imm32(0u), f.ir.Imm32(8u)); })},
        {"an index before the buffer is unbounded",
         rebase(~15u, 0u, [](BoundsFixture& f) { return f.ir.Imm32(0u - 4u); })},
        {"an index minus an unrelated address is unbounded",
         [&](BoundsFixture& f) {
             return U32{f.ir.ISub(small_index(f),
                                  U32{f.ir.BitwiseAnd(f.Unknown(), f.ir.Imm32(~15u))})};
         }},
        {"an address that counts its base twice is unbounded",
         rebase(~15u, 0u, [](BoundsFixture& f) { return f.Unknown(); })},
        {"an unknown offset is unbounded", [](BoundsFixture& f) { return f.Unknown(); }},
        {"a subtraction that may wrap is unbounded",
         [](BoundsFixture& f) {
             return U32{
                 f.ir.ISub(U32{f.ir.BitwiseAnd(f.Unknown(), f.ir.Imm32(28u))}, f.ir.Imm32(4u))};
         }},
        // Wide ranges, whose wrapped end would still be past their beginning
        {"an addition that may wrap is unbounded",
         [](BoundsFixture& f) {
             const U32 half{f.ir.ShiftRightLogical(f.Unknown(), f.ir.Imm32(1u))};
             return U32{f.ir.IAdd(U32{f.ir.IAdd(half, half)},
                                  U32{f.ir.BitwiseAnd(f.Unknown(), f.ir.Imm32(16u))})};
         }},
        {"a multiplication that may wrap is unbounded",
         [](BoundsFixture& f) {
             return U32{f.ir.IMul(U32{f.ir.ShiftRightLogical(f.Unknown(), f.ir.Imm32(1u))},
                                  f.ir.Imm32(6u))};
         }},
        {"a left shift that may lose bits is unbounded",
         [](BoundsFixture& f) {
             return U32{f.ir.ShiftLeftLogical(
                 U32{f.ir.ShiftRightLogical(f.Unknown(), f.ir.Imm32(1u))}, f.ir.Imm32(2u))};
         }},
        {"a clamp whose minimum exceeds its maximum is unbounded",
         [](BoundsFixture& f) {
             return f.ir.UClamp(f.Unknown(), f.ir.Imm32(64u), f.ir.Imm32(16u));
         }},
        {"a clamp with an unknown minimum is unbounded",
         [](BoundsFixture& f) { return f.ir.UClamp(f.Unknown(), f.Unknown(), f.ir.Imm32(16u)); }},
        {"a right shift by 32 is unbounded",
         [](BoundsFixture& f) {
             return U32{f.ir.ShiftRightLogical(f.Unknown(), f.ir.Imm32(32u))};
         }},
        {"a left shift by 32 is unbounded",
         [](BoundsFixture& f) {
             return U32{f.ir.ShiftLeftLogical(U32{f.ir.BitwiseAnd(f.Unknown(), f.ir.Imm32(3u))},
                                              f.ir.Imm32(32u))};
         }},
    }};
    for (const std::pair<const char*, MakeOffset>& entry : unbounded) {
        Check(!range(Opcode::WriteStorage32, entry.second).bounded, entry.first);
    }

    // The last bytes of the address space: the end of the store does not fit
    Check(!constant(Opcode::WriteStorage32, 0xFFFFFFFCu).bounded, "an end past 4 GiB is unbounded");

    // Long chains stop at the depth limit instead of recursing on
    for (const uint32_t length : {8u, 5000u}) {
        const Shader::StorageBufferWriteRange chain{
            range(Opcode::WriteStorage32, [length](BoundsFixture& f) {
                U32 offset{f.ir.BitwiseAnd(f.Unknown(), f.ir.Imm32(4u))};
                for (uint32_t i = 0; i < length; ++i) {
                    offset = U32{f.ir.IAdd(offset, f.ir.Imm32(4u))};
                }
                return offset;
            })};
        Check(chain.bounded == (length == 8u), "only short chains are followed");
    }
}

void TestStorageWriteBoundsPhis() {
    using Shader::IR::Opcode;
    using Shader::IR::U32;
    using Shader::IR::Value;
    // Merge of two known offsets
    {
        BoundsFixture f;
        Shader::IR::Inst& phi{f.Phi()};
        phi.AddPhiOperand(f.block, f.ir.Imm32(8u));
        phi.AddPhiOperand(f.block, f.ir.Imm32(40u));
        f.Write(Opcode::WriteStorage32, U32{Value{&phi}});
        CheckRange(f.Collect(), 8u, 44u, "a phi covers all of its operands");
    }
    // One operand is not known
    {
        BoundsFixture f;
        const U32 unknown{f.Unknown()};
        Shader::IR::Inst& phi{f.Phi()};
        phi.AddPhiOperand(f.block, f.ir.Imm32(8u));
        phi.AddPhiOperand(f.block, unknown);
        f.Write(Opcode::WriteStorage32, U32{Value{&phi}});
        Check(!f.Collect().bounded, "a phi with an unknown operand is unbounded");
    }
    // Loop counter: unbounded, but masking it bounds the offset whatever the count. Both orders of
    // the writes, as the first one decides what the analysis remembers about the cycle.
    for (const bool masked_first : {false, true}) {
        for (const bool only_masked : {false, true}) {
            BoundsFixture f;
            Shader::IR::Inst& phi{f.Phi()};
            const U32 counter{Value{&phi}};
            const U32 next{f.ir.IAdd(counter, f.ir.Imm32(4u))};
            phi.AddPhiOperand(f.block, f.ir.Imm32(0u));
            phi.AddPhiOperand(f.block, next);
            const U32 masked{f.ir.BitwiseAnd(next, f.ir.Imm32(60u))};
            if (masked_first || only_masked) {
                f.Write(Opcode::WriteStorage32, masked);
            }
            if (!only_masked) {
                f.Write(Opcode::WriteStorage32, counter);
            }
            if (!masked_first && !only_masked) {
                f.Write(Opcode::WriteStorage32, masked);
            }
            const Shader::StorageBufferWriteRange range{f.Collect()};
            if (only_masked) {
                CheckRange(range, 0u, 64u, "a masked loop counter is bounded");
            } else {
                Check(!range.bounded, "a loop counter is unbounded");
            }
        }
    }
}

void TestStorageWriteBoundsDescriptors() {
    using Shader::IR::Opcode;
    // Several writes, to two buffers
    {
        BoundsFixture f;
        f.program.info.storage_buffers_descriptors.push_back(
            {.cbuf_index = 0, .cbuf_offset = 0x320, .count = 1, .is_written = true});
        f.Write(Opcode::WriteStorage32, f.ir.Imm32(4u));
        f.Write(Opcode::WriteStorage32, f.ir.Imm32(96u));
        EmitWriteStorage32(*f.block, f.ir.Imm32(1u), f.Unknown(), f.ir.Imm32(1u));
        CheckRange(f.Collect(), 4u, 100u, "writes to one buffer join their ranges");
        Check(!f.program.info.storage_buffers_descriptors[1].write_range.bounded,
              "an unknown write leaves its own buffer unbounded");
    }
    // An unbounded buffer does not end the analysis of the others
    {
        BoundsFixture f;
        f.program.info.storage_buffers_descriptors.push_back(
            {.cbuf_index = 0, .cbuf_offset = 0x320, .count = 1, .is_written = true});
        EmitWriteStorage32(*f.block, f.ir.Imm32(1u), f.Unknown(), f.ir.Imm32(1u));
        EmitWriteStorage32(*f.block, f.ir.Imm32(1u), f.Unknown(), f.ir.Imm32(1u));
        f.Write(Opcode::WriteStorage32, f.ir.Imm32(12u));
        CheckRange(f.Collect(), 12u, 16u, "a buffer is bounded whatever the others are");
    }
    // Descriptors the analysis has to leave alone
    for (uint32_t variant = 0; variant < 4u; ++variant) {
        BoundsFixture f;
        Shader::StorageBufferDescriptor& desc{f.program.info.storage_buffers_descriptors[0]};
        desc.write_range = {.begin = 0u, .end = 4u, .bounded = true};
        switch (variant) {
        case 0:
            desc.count = 2;
            break;
        case 1:
            desc.untracked_writes_only = true;
            break;
        case 2:
            desc.is_pointer_window = true;
            break;
        default:
            desc.is_written = false;
            break;
        }
        f.Write(Opcode::WriteStorage32, f.ir.Imm32(16u));
        Check(!f.Collect().bounded, "arrays, windows and untracked writes stay unbounded");
    }

    // Joining the two vertex stages
    using Shader::StorageBufferDescriptor;
    using Shader::StorageBufferWriteRange;
    const StorageBufferWriteRange low{.begin = 16u, .end = 32u, .bounded = true};
    const StorageBufferWriteRange high{.begin = 64u, .end = 80u, .bounded = true};
    const auto join = [](const StorageBufferDescriptor& lhs, const StorageBufferDescriptor& rhs) {
        Shader::Info base{};
        Shader::Info source{};
        base.storage_buffers_descriptors.push_back(lhs);
        source.storage_buffers_descriptors.push_back(rhs);
        Shader::Optimization::JoinStorageInfo(base, source);
        Check(base.storage_buffers_descriptors.size() == 1, "the same buffer joins");
        return base.storage_buffers_descriptors[0].write_range;
    };
    const auto descriptor = [](bool is_written, const StorageBufferWriteRange& range,
                               bool untracked = false) {
        return StorageBufferDescriptor{.cbuf_index = 0,
                                       .cbuf_offset = 0x310,
                                       .count = 1,
                                       .is_written = is_written,
                                       .untracked_writes_only = untracked,
                                       .write_range = range};
    };
    CheckRange(join(descriptor(true, low), descriptor(true, high)), 16u, 80u,
               "joined writes cover both ranges");
    CheckRange(join(descriptor(false, {}), descriptor(true, high)), 64u, 80u,
               "a stage that only reads adds nothing (source writes)");
    CheckRange(join(descriptor(true, low), descriptor(false, {})), 16u, 32u,
               "a stage that only reads adds nothing (base writes)");
    Check(!join(descriptor(true, low), descriptor(true, {})).bounded &&
              !join(descriptor(true, {}), descriptor(true, high)).bounded,
          "an unbounded stage makes the join unbounded");
    Check(!join(descriptor(true, {}, true), descriptor(true, {}, true)).bounded,
          "untracked writes stay unbounded");
}

// Random offset, `depth` operations deep. Constants are small often enough for bounds to exist.
Shader::IR::U32 RandomOffset(BoundsFixture& f, Random& random, uint32_t depth) {
    using Shader::IR::U32;
    Shader::IR::IREmitter& ir{f.ir};
    if (depth == 0u) {
        if (random.Below(2u) == 0u) {
            return ir.GetCbuf(ir.Imm32(0u), ir.Imm32(random.Below(4u) * 4u));
        }
        return ir.Imm32(random.Below(4u) == 0u ? random.Next() : random.Below(256u));
    }
    const U32 a{RandomOffset(f, random, depth - 1u)};
    switch (random.Below(12u)) {
    case 10:
    case 11: {
        const U32 base{ir.GetCbuf(ir.Imm32(0u), ir.Imm32(random.Below(4u) * 4u))};
        const uint32_t low_bits{random.Below(8u) == 0u ? random.Next() : (1u << random.Below(9u)) - 1u};
        const U32 index{U32{ir.BitwiseAnd(a, ir.Imm32(random.Below(1024u)))}};
        return U32{
            ir.ISub(U32{ir.IAdd(index, base)}, U32{ir.BitwiseAnd(base, ir.Imm32(~low_bits))})};
    }
    case 0:
        return U32{ir.IAdd(a, RandomOffset(f, random, depth - 1u))};
    case 1:
        return U32{ir.ISub(a, RandomOffset(f, random, depth - 1u))};
    case 2:
        return U32{ir.IMul(a, RandomOffset(f, random, depth - 1u))};
    case 3:
        return ir.UMin(a, RandomOffset(f, random, depth - 1u));
    case 4:
        return U32{ir.Select(ir.ILessThan(f.Unknown(), ir.Imm32(random.Next()), false), a,
                             RandomOffset(f, random, depth - 1u))};
    case 5:
        return U32{ir.ShiftLeftLogical(a, ir.Imm32(random.Below(36u)))};
    case 6:
        return U32{ir.ShiftRightLogical(a, ir.Imm32(random.Below(36u)))};
    case 7:
        return ir.UClamp(a, ir.Imm32(random.Below(128u)), ir.Imm32(random.Below(256u)));
    case 8: {
        const uint32_t count{random.Below(17u)};
        return ir.BitFieldExtract(a, ir.Imm32(random.Below(16u)), ir.Imm32(count), false);
    }
    default:
        return U32{ir.BitwiseAnd(a, RandomOffset(f, random, depth - 1u))};
    }
}

void TestStorageWriteBoundsAreSound() {
    constexpr std::array<Shader::IR::Opcode, 5> opcodes{
        Shader::IR::Opcode::WriteStorageU8, Shader::IR::Opcode::WriteStorageU16,
        Shader::IR::Opcode::WriteStorage32, Shader::IR::Opcode::WriteStorage64,
        Shader::IR::Opcode::WriteStorage128};
    uint32_t num_bounded{};
    for (uint32_t seed = 0; seed < 4000; ++seed) {
        Random random{seed};
        BoundsFixture fixture;
        fixture.Write(opcodes[random.Below(static_cast<uint32_t>(opcodes.size()))],
                      RandomOffset(fixture, random, 1u + random.Below(4u)));
        const Shader::StorageBufferWriteRange range{fixture.Collect()};
        if (!range.bounded) {
            continue;
        }
        ++num_bounded;
        for (uint32_t sample = 0; sample < 64u; ++sample) {
            std::array<uint32_t, 4> cbuf{};
            for (uint32_t& word : cbuf) {
                constexpr std::array<uint32_t, 6> edges{0u,          1u,          31u,
                                                   0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu};
                const uint32_t choice{random.Below(8u)};
                word = choice < edges.size() ? edges[choice] : random.Next();
            }
            Interpreter interpreter{[&cbuf](uint32_t offset) { return cbuf[offset / 4u]; }};
            interpreter.Run(fixture.block);
            const StorageWrite& write{interpreter.writes.at(0)};
            const uint64_t begin{write.offset & ~(write.width - 1u)};
            if (begin < range.begin || begin + write.width > range.end) {
                Check(false, ("random offset " + std::to_string(seed) + ": " +
                              std::to_string(write.width) + " bytes at " + std::to_string(begin) +
                              " are outside of [" + std::to_string(range.begin) + ", " +
                              std::to_string(range.end) + ")")
                                 .c_str());
                break;
            }
        }
    }
    Check(num_bounded > 400u, "random offsets are bounded often enough to test the analysis");
}

// -----------------------------------------------------------------------------
// 4. Differential FP rounding, NaNs, signed zero, denormals (FMZ), subgroup & memory effects
// -----------------------------------------------------------------------------
void TestDifferentialFpSubgroupMemory() {
    NullEnvironment env{Shader::Stage::Compute};

    // 4a. Rounding modes (RN vs RM vs RP vs RZ) and FMZ (FTZ vs None) must never be merged by CSE
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::F32 x{
            ir.BitCast<Shader::IR::F32>(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u)))};
        const Shader::IR::F32 y{
            ir.BitCast<Shader::IR::F32>(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(4u)))};

        Shader::IR::FpControl rn{};
        rn.rounding = Shader::IR::FpRounding::RN;
        Shader::IR::FpControl rm{};
        rm.rounding = Shader::IR::FpRounding::RM;
        Shader::IR::FpControl rp{};
        rp.rounding = Shader::IR::FpRounding::RP;
        Shader::IR::FpControl rz{};
        rz.rounding = Shader::IR::FpRounding::RZ;
        Shader::IR::FpControl ftz{};
        ftz.fmz_mode = Shader::IR::FmzMode::FTZ;

        const Shader::IR::F32 a0{ir.FPAdd(x, y, rn)};
        const Shader::IR::F32 a1{ir.FPAdd(x, y, rm)};
        const Shader::IR::F32 a2{ir.FPAdd(x, y, rp)};
        const Shader::IR::F32 a3{ir.FPAdd(x, y, rz)};
        const Shader::IR::F32 a4{ir.FPAdd(x, y, ftz)};
        const Shader::IR::F32 a5{ir.FPAdd(x, y, rn)}; // duplicate of a0 -> MUST be CSE'd

        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.BitCast<Shader::IR::U32>(a0));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(4u), ir.BitCast<Shader::IR::U32>(a1));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(8u), ir.BitCast<Shader::IR::U32>(a2));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(12u), ir.BitCast<Shader::IR::U32>(a3));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(16u), ir.BitCast<Shader::IR::U32>(a4));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(20u), ir.BitCast<Shader::IR::U32>(a5));

        program.blocks = {b};
        program.post_order_blocks = {b};

        Shader::Optimization::ConstantPropagationPass(env, program);
        Shader::Optimization::SsaCsePass(program);
        Shader::Optimization::DeadCodeEliminationPass(program);

        Check(CountOpcode(program, Shader::IR::Opcode::FPAdd32) == 5,
              "CSE keeps distinct RN/RM/RP/RZ/FTZ FPAdd32 and deduplicates identical RN");
    }

    // 4b. Signed zero (+0.0f vs -0.0f) and NaN immediates must stay distinct in CSE
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::F32 x{
            ir.BitCast<Shader::IR::F32>(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u)))};
        const float pos_zero{0.0f};
        const float neg_zero{-0.0f};
        const float qnan1{Common::BitCast<float>(0x7fc00001u)};
        const float qnan2{Common::BitCast<float>(0x7fc00002u)};

        const Shader::IR::F32 z_pos{ir.FPAdd(x, ir.Imm32(pos_zero))};
        const Shader::IR::F32 z_neg{ir.FPAdd(x, ir.Imm32(neg_zero))};
        const Shader::IR::F32 n1{ir.FPMul(x, ir.Imm32(qnan1))};
        const Shader::IR::F32 n2{ir.FPMul(x, ir.Imm32(qnan2))};

        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.BitCast<Shader::IR::U32>(z_pos));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(4u), ir.BitCast<Shader::IR::U32>(z_neg));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(8u), ir.BitCast<Shader::IR::U32>(n1));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(12u), ir.BitCast<Shader::IR::U32>(n2));

        program.blocks = {b};
        program.post_order_blocks = {b};

        Shader::Optimization::ConstantPropagationPass(env, program);
        Shader::Optimization::SsaCsePass(program);
        Shader::Optimization::DeadCodeEliminationPass(program);

        Check(CountOpcode(program, Shader::IR::Opcode::FPAdd32) == 2,
              "CSE keeps +0.0f and -0.0f distinct");
        Check(CountOpcode(program, Shader::IR::Opcode::FPMul32) == 2,
              "CSE keeps distinct NaN payloads separate");
    }

    // 4c. Subgroup operations: LaneId/SubgroupEqMask CSE'd, ShuffleIndex never CSE'd
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        const Shader::IR::U32 lane1{ir.LaneId()};
        const Shader::IR::U32 lane2{ir.LaneId()};
        const Shader::IR::U32 shf1{
            ir.ShuffleIndex(lane1, ir.Imm32(0u), ir.Imm32(31u), ir.Imm32(0u))};
        const Shader::IR::U32 shf2{
            ir.ShuffleIndex(lane2, ir.Imm32(0u), ir.Imm32(31u), ir.Imm32(0u))};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.IAdd(shf1, shf2));
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(4u), ir.SubgroupEqMask());
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(8u), ir.SubgroupEqMask());
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(12u), ir.SubgroupLtMask());

        program.blocks = {b};
        program.post_order_blocks = {b};

        Shader::Optimization::SsaCsePass(program);
        Shader::Optimization::DeadCodeEliminationPass(program);

        Check(CountOpcode(program, Shader::IR::Opcode::LaneId) == 1,
              "CSE deduplicates pure LaneId");
        Check(CountOpcode(program, Shader::IR::Opcode::SubgroupEqMask) == 1 &&
                  CountOpcode(program, Shader::IR::Opcode::SubgroupLtMask) == 1,
              "CSE deduplicates a subgroup mask, but not two different ones");
        Check(CountOpcode(program, Shader::IR::Opcode::ShuffleIndex) == 2,
              "CSE preserves subgroup ShuffleIndex operations");
    }

    // 4d. Memory effects: barriers, storage writes, and FP/int atomics never CSE'd or DCE'd
    {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::IR::Program program;
        program.stage = Shader::Stage::Compute;
        Shader::IR::Block* const b{block_pool.Create(inst_pool)};
        Shader::IR::IREmitter ir{*b};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.Imm32(1u));
        ir.DeviceMemoryBarrier();
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.Imm32(1u));
        EmitStorageAtomicIAdd32(*b, ir.Imm32(0u), ir.Imm32(4u), ir.Imm32(1u));
        EmitStorageAtomicIAdd32(*b, ir.Imm32(0u), ir.Imm32(4u), ir.Imm32(1u));
        EmitStorageAtomicAddF32(*b, ir.Imm32(0u), ir.Imm32(8u), ir.Imm32(1.0f));
        EmitStorageAtomicAddF32(*b, ir.Imm32(0u), ir.Imm32(8u), ir.Imm32(1.0f));

        program.blocks = {b};
        program.post_order_blocks = {b};

        Shader::Optimization::ConstantPropagationPass(env, program);
        Shader::Optimization::SsaCsePass(program);
        Shader::Optimization::DeadCodeEliminationPass(program);

        Check(CountOpcode(program, Shader::IR::Opcode::WriteStorage32) == 2,
              "memory writes preserved across CSE + DCE");
        Check(CountOpcode(program, Shader::IR::Opcode::DeviceMemoryBarrier) == 1,
              "device memory barrier preserved across CSE + DCE");
        Check(CountOpcode(program, Shader::IR::Opcode::StorageAtomicIAdd32) == 2,
              "integer atomics preserved across CSE + DCE even with 0 uses");
        Check(CountOpcode(program, Shader::IR::Opcode::StorageAtomicAddF32) == 2,
              "float atomics preserved across CSE + DCE even with 0 uses");
    }
}

// Constant folding of floats, compared with the arithmetic of the host (round to nearest, denormals
// kept). Any other mode must stay an instruction with its operands untouched.
void TestFloatConstantFolding() {
    using Shader::IR::FmzMode;
    using Shader::IR::FpRounding;
    NullEnvironment env{Shader::Stage::Compute};
    constexpr std::array<uint32_t, 12> operands{
        0x00000000u, 0x80000000u, // zeros
        0x00000001u, 0x80000001u, // smallest denormals
        0x007FFFFFu, 0x00800000u, // largest denormal, smallest normal
        0x3F800000u, 0x33000000u, // 1 and 2^-25, whose sum depends on the rounding
        0x3F800001u, 0x7F800000u, // next after 1, infinity
        0x7FC00001u, 0xFF800000u, // NaN with a payload, -infinity
    };
    constexpr std::array<FpRounding, 5> roundings{FpRounding::DontCare, FpRounding::RN,
                                                  FpRounding::RM, FpRounding::RP, FpRounding::RZ};
    constexpr std::array<FmzMode, 3> fmz_modes{FmzMode::DontCare, FmzMode::None, FmzMode::FTZ};
    bool folds_match{true};
    bool others_kept{true};
    for (const FpRounding rounding : roundings) {
        for (const FmzMode fmz_mode : fmz_modes) {
            Shader::IR::FpControl control{};
            control.rounding = rounding;
            control.fmz_mode = fmz_mode;
            const bool foldable{(rounding == FpRounding::DontCare || rounding == FpRounding::RN) &&
                                (fmz_mode == FmzMode::DontCare || fmz_mode == FmzMode::None)};
            for (const uint32_t a : operands) {
                for (const uint32_t b : operands) {
                    for (const bool is_add : {false, true}) {
                        const float lhs{Common::BitCast<float>(a)};
                        const float rhs{Common::BitCast<float>(b)};
                        BoundsFixture f;
                        const Shader::IR::F32 result{
                            is_add ? f.ir.FPAdd(f.ir.Imm32(lhs), f.ir.Imm32(rhs), control)
                                   : f.ir.FPMul(f.ir.Imm32(lhs), f.ir.Imm32(rhs), control)};
                        const Shader::IR::Inst* const inst{result.Inst()};
                        Shader::Optimization::ConstantPropagationPass(env, f.program);
                        const Shader::IR::Value value{result.Resolve()};
                        if (foldable) {
                            const float expected{is_add ? lhs + rhs : lhs * rhs};
                            folds_match &=
                                value.IsImmediate() &&
                                (std::isnan(expected) ? std::isnan(value.F32())
                                                      : Common::BitCast<uint32_t>(value.F32()) ==
                                                            Common::BitCast<uint32_t>(expected));
                        } else {
                            others_kept &= !value.IsImmediate() && value.Inst() == inst &&
                                           Common::BitCast<uint32_t>(inst->Arg(0).F32()) == a &&
                                           Common::BitCast<uint32_t>(inst->Arg(1).F32()) == b;
                        }
                    }
                }
            }
        }
    }
    Check(folds_match, "folded floats match the host, zeros' signs and denormals included");
    Check(others_kept, "directed rounding and flushed denormals are never folded");
}

} // namespace

int main() {
    TestDominatorTreeGeneration();
    TestDominatorTreeAgainstBruteForce();
    TestDominatorTreeOfLongProgram();
    TestSsaRewriteParity();
    TestSsaRewriteAgainstRegisters(600u, kNumVariableKinds, 10u);
    TestSsaRewriteAgainstRegisters(40u, 400u, 300u);
    TestSsaRewriteLoopEndWrites();
    TestSsaRewriteNestedLoops();
    TestSsaRewriteGotoOrder();
    TestPassesReportMutations();
    TestStorageWriteBounds();
    TestStorageWriteBoundsPerOpcode();
    TestStorageWriteBoundsPhis();
    TestStorageWriteBoundsDescriptors();
    TestStorageWriteBoundsAreSound();
    TestDifferentialFpSubgroupMemory();
    TestFloatConstantFolding();
    if (g_failures != 0) {
        std::printf("shader_lot7_differential: %u failures\n", g_failures);
        return 1;
    }
    std::printf("shader_lot7_differential: all checks passed\n");
    return 0;
}
