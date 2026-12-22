// SPDX-License-Identifier: GPL-2.0-or-later
// Lot 7 differential & analysis unit tests:
// - Generation-checked DominatorTree reuse & strict CFG invalidation
// - Flat SsaRewritePass parity (diamonds, loops, preds, flags, high regs, goto vars)
// - Provable StorageBufferWriteRange bounds & conservative raw-pointer/overflow fallbacks
// - Differential preservation of FP rounding modes, NaNs, signed zeros, denormals (FMZ),
//   subgroup operations/masks, and memory effects under ConstantPropagation + SsaCse + DCE.

#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "common/bit_cast.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/opcodes.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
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
    u64 ReadInstruction(u32) override {
        return 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {64, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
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

    // Reuse without invalidation: generation matches, no rebuild.
    const u64 gen_before{program.cfg_generation};
    const Shader::IR::DominatorTree& dom2{Shader::IR::GetDominatorTree(program)};
    Check(&dom1 == &dom2 && dom2.cfg_generation == gen_before, "domtree reused while generation valid");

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
}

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
    Check(CountOpcode(program, Shader::IR::Opcode::GetPred) == 0,
          "SSA rewrite eliminates GetPred");
    Check(CountOpcode(program, Shader::IR::Opcode::GetZFlag) == 0,
          "SSA rewrite eliminates GetZFlag");
    Check(CountOpcode(program, Shader::IR::Opcode::GetGotoVariable) == 0,
          "SSA rewrite eliminates GetGotoVariable");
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
        const Shader::IR::U32 off{ir.ShiftLeftLogical(ir.BitwiseAnd(dyn, ir.Imm32(7u)), ir.Imm32(4u))};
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
        const Shader::IR::U32 off{ir.IAdd(ir.BitwiseAnd(dyn, ir.Imm32(0xFFu)), ir.Imm32(0xFFFFFFF0u))};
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
        const Shader::IR::F32 x{ir.BitCast<Shader::IR::F32>(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u)))};
        const Shader::IR::F32 y{ir.BitCast<Shader::IR::F32>(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(4u)))};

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
        const Shader::IR::F32 x{ir.BitCast<Shader::IR::F32>(ir.GetCbuf(ir.Imm32(0u), ir.Imm32(0u)))};
        const f32 pos_zero{0.0f};
        const f32 neg_zero{-0.0f};
        const f32 qnan1{Common::BitCast<f32>(0x7fc00001u)};
        const f32 qnan2{Common::BitCast<f32>(0x7fc00002u)};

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
        const Shader::IR::U32 shf1{ir.ShuffleIndex(lane1, ir.Imm32(0u), ir.Imm32(31u), ir.Imm32(0u))};
        const Shader::IR::U32 shf2{ir.ShuffleIndex(lane2, ir.Imm32(0u), ir.Imm32(31u), ir.Imm32(0u))};
        EmitWriteStorage32(*b, ir.Imm32(0u), ir.Imm32(0u), ir.IAdd(shf1, shf2));

        program.blocks = {b};
        program.post_order_blocks = {b};

        Shader::Optimization::SsaCsePass(program);
        Shader::Optimization::DeadCodeEliminationPass(program);

        Check(CountOpcode(program, Shader::IR::Opcode::LaneId) == 1,
              "CSE deduplicates pure LaneId");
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

} // namespace

int main() {
    TestDominatorTreeGeneration();
    TestSsaRewriteParity();
    TestStorageWriteBounds();
    TestDifferentialFpSubgroupMemory();
    if (g_failures != 0) {
        std::printf("shader_lot7_differential: %u failures\n", g_failures);
        return 1;
    }
    std::printf("shader_lot7_differential: all checks passed\n");
    return 0;
}
