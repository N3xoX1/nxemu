// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// H1.2: Dominator-tree SSA Common Subexpression Elimination (GVN/CSE).
// Eliminates duplicate pure SSA expressions and duplicate immutable uniform/built-in loads
// (GetCbuf*, WorkgroupId, LocalInvocationId, etc.) across dominating blocks while strictly
// preserving FpControl flags, pseudo-op associations, Phi contiguity, and Undef semantics.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "common/bit_cast.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/opcodes.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {

bool IsUndefOpcode(IR::Opcode op) noexcept {
    switch (op) {
    case IR::Opcode::UndefU1:
    case IR::Opcode::UndefU8:
    case IR::Opcode::UndefU16:
    case IR::Opcode::UndefU32:
    case IR::Opcode::UndefU64:
        return true;
    default:
        return false;
    }
}

bool IsCommutativeCseOpcode(IR::Opcode op) noexcept {
    switch (op) {
    case IR::Opcode::IAdd32:
    case IR::Opcode::IAdd64:
    case IR::Opcode::IMul32:
    case IR::Opcode::BitwiseAnd32:
    case IR::Opcode::BitwiseOr32:
    case IR::Opcode::BitwiseXor32:
    case IR::Opcode::LogicalAnd:
    case IR::Opcode::LogicalOr:
    case IR::Opcode::LogicalXor:
    case IR::Opcode::IEqual:
    case IR::Opcode::INotEqual:
    // Keep arithmetic operand order: NaN payloads can be observed through bitcasts.
    case IR::Opcode::FPOrdEqual16:
    case IR::Opcode::FPOrdEqual32:
    case IR::Opcode::FPOrdEqual64:
    case IR::Opcode::FPOrdNotEqual16:
    case IR::Opcode::FPOrdNotEqual32:
    case IR::Opcode::FPOrdNotEqual64:
    case IR::Opcode::FPUnordEqual16:
    case IR::Opcode::FPUnordEqual32:
    case IR::Opcode::FPUnordEqual64:
    case IR::Opcode::FPUnordNotEqual16:
    case IR::Opcode::FPUnordNotEqual32:
    case IR::Opcode::FPUnordNotEqual64:
    case IR::Opcode::SMin32:
    case IR::Opcode::UMin32:
    case IR::Opcode::SMax32:
    case IR::Opcode::UMax32:
        return true;
    default:
        return false;
    }
}

bool IsCseEligible(const IR::Inst& inst, bool allow_input_attr) noexcept {
    if (inst.HasAssociatedPseudoOperation()) {
        return false;
    }
    switch (inst.GetOpcode()) {
    // Immutable uniform & built-in reads
    case IR::Opcode::GetAttribute:
    case IR::Opcode::GetAttributeU32:
        if (!allow_input_attr) {
            return false;
        }
        // Geometry shaders can alias input/output ctx.layer in SPIR-V; never CSE across writes.
        if (inst.Arg(0).Attribute() == IR::Attribute::Layer) {
            return false;
        }
        return true;
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
    case IR::Opcode::GetCbufU32:
    case IR::Opcode::GetCbufF32:
    case IR::Opcode::GetCbufU32x2:
    case IR::Opcode::WorkgroupId:
    case IR::Opcode::LocalInvocationId:
    case IR::Opcode::InvocationId:
    case IR::Opcode::LaneId:
    case IR::Opcode::SubgroupEqMask:
    case IR::Opcode::SubgroupLtMask:
    case IR::Opcode::SubgroupLeMask:
    case IR::Opcode::SubgroupGtMask:
    case IR::Opcode::SubgroupGeMask:
    case IR::Opcode::YDirection:
    // Pure integer & bitwise ALU
    case IR::Opcode::IAdd32:
    case IR::Opcode::IAdd64:
    case IR::Opcode::ISub32:
    case IR::Opcode::ISub64:
    case IR::Opcode::IMul32:
    case IR::Opcode::INeg32:
    case IR::Opcode::INeg64:
    case IR::Opcode::IAbs32:
    case IR::Opcode::BitwiseAnd32:
    case IR::Opcode::BitwiseOr32:
    case IR::Opcode::BitwiseXor32:
    case IR::Opcode::BitwiseNot32:
    case IR::Opcode::ShiftLeftLogical32:
    case IR::Opcode::ShiftLeftLogical64:
    case IR::Opcode::ShiftRightLogical32:
    case IR::Opcode::ShiftRightLogical64:
    case IR::Opcode::ShiftRightArithmetic32:
    case IR::Opcode::ShiftRightArithmetic64:
    case IR::Opcode::BitFieldUExtract:
    case IR::Opcode::BitFieldSExtract:
    case IR::Opcode::BitFieldInsert:
    case IR::Opcode::BitReverse32:
    case IR::Opcode::BitCount32:
    case IR::Opcode::FindSMsb32:
    case IR::Opcode::FindUMsb32:
    case IR::Opcode::SMin32:
    case IR::Opcode::UMin32:
    case IR::Opcode::SMax32:
    case IR::Opcode::UMax32:
    case IR::Opcode::SClamp32:
    case IR::Opcode::UClamp32:
    // Comparisons, logical, select
    case IR::Opcode::IEqual:
    case IR::Opcode::INotEqual:
    case IR::Opcode::SLessThan:
    case IR::Opcode::ULessThan:
    case IR::Opcode::SLessThanEqual:
    case IR::Opcode::ULessThanEqual:
    case IR::Opcode::SGreaterThan:
    case IR::Opcode::UGreaterThan:
    case IR::Opcode::SGreaterThanEqual:
    case IR::Opcode::UGreaterThanEqual:
    case IR::Opcode::FPOrdEqual16:
    case IR::Opcode::FPOrdEqual32:
    case IR::Opcode::FPOrdEqual64:
    case IR::Opcode::FPOrdNotEqual16:
    case IR::Opcode::FPOrdNotEqual32:
    case IR::Opcode::FPOrdNotEqual64:
    case IR::Opcode::FPOrdLessThan16:
    case IR::Opcode::FPOrdLessThan32:
    case IR::Opcode::FPOrdLessThan64:
    case IR::Opcode::FPOrdGreaterThan16:
    case IR::Opcode::FPOrdGreaterThan32:
    case IR::Opcode::FPOrdGreaterThan64:
    case IR::Opcode::FPOrdLessThanEqual16:
    case IR::Opcode::FPOrdLessThanEqual32:
    case IR::Opcode::FPOrdLessThanEqual64:
    case IR::Opcode::FPOrdGreaterThanEqual16:
    case IR::Opcode::FPOrdGreaterThanEqual32:
    case IR::Opcode::FPOrdGreaterThanEqual64:
    case IR::Opcode::FPUnordEqual16:
    case IR::Opcode::FPUnordEqual32:
    case IR::Opcode::FPUnordEqual64:
    case IR::Opcode::FPUnordNotEqual16:
    case IR::Opcode::FPUnordNotEqual32:
    case IR::Opcode::FPUnordNotEqual64:
    case IR::Opcode::FPUnordLessThan16:
    case IR::Opcode::FPUnordLessThan32:
    case IR::Opcode::FPUnordLessThan64:
    case IR::Opcode::FPUnordGreaterThan16:
    case IR::Opcode::FPUnordGreaterThan32:
    case IR::Opcode::FPUnordGreaterThan64:
    case IR::Opcode::FPUnordLessThanEqual16:
    case IR::Opcode::FPUnordLessThanEqual32:
    case IR::Opcode::FPUnordLessThanEqual64:
    case IR::Opcode::FPUnordGreaterThanEqual16:
    case IR::Opcode::FPUnordGreaterThanEqual32:
    case IR::Opcode::FPUnordGreaterThanEqual64:
    case IR::Opcode::LogicalAnd:
    case IR::Opcode::LogicalOr:
    case IR::Opcode::LogicalXor:
    case IR::Opcode::LogicalNot:
    case IR::Opcode::SelectU1:
    case IR::Opcode::SelectU8:
    case IR::Opcode::SelectU16:
    case IR::Opcode::SelectU32:
    case IR::Opcode::SelectU64:
    case IR::Opcode::SelectF16:
    case IR::Opcode::SelectF32:
    case IR::Opcode::SelectF64:
    // Pure floating-point (FpControl flags are part of the ExprKey)
    case IR::Opcode::FPAdd16:
    case IR::Opcode::FPAdd32:
    case IR::Opcode::FPAdd64:
    case IR::Opcode::FPMul16:
    case IR::Opcode::FPMul32:
    case IR::Opcode::FPMul64:
    case IR::Opcode::FPFma16:
    case IR::Opcode::FPFma32:
    case IR::Opcode::FPFma64:
    case IR::Opcode::FPNeg16:
    case IR::Opcode::FPNeg32:
    case IR::Opcode::FPNeg64:
    case IR::Opcode::FPAbs16:
    case IR::Opcode::FPAbs32:
    case IR::Opcode::FPAbs64:
    case IR::Opcode::FPSaturate16:
    case IR::Opcode::FPSaturate32:
    case IR::Opcode::FPSaturate64:
    case IR::Opcode::FPClamp16:
    case IR::Opcode::FPClamp32:
    case IR::Opcode::FPClamp64:
    case IR::Opcode::FPMin32:
    case IR::Opcode::FPMax32:
    case IR::Opcode::FPRecip32:
    case IR::Opcode::FPRecipSqrt32:
    case IR::Opcode::FPSqrt:
    case IR::Opcode::FPSin:
    case IR::Opcode::FPCos:
    case IR::Opcode::FPExp2:
    case IR::Opcode::FPLog2:
    case IR::Opcode::FPRoundEven32:
    case IR::Opcode::FPFloor32:
    case IR::Opcode::FPCeil32:
    case IR::Opcode::FPTrunc32:
    // Bitcasts, conversions, pack/unpack, composites
    case IR::Opcode::BitCastF16U16:
    case IR::Opcode::BitCastU16F16:
    case IR::Opcode::BitCastF32U32:
    case IR::Opcode::BitCastU32F32:
    case IR::Opcode::BitCastF64U64:
    case IR::Opcode::BitCastU64F64:
    case IR::Opcode::PackHalf2x16:
    case IR::Opcode::UnpackHalf2x16:
    case IR::Opcode::PackFloat2x16:
    case IR::Opcode::UnpackFloat2x16:
    case IR::Opcode::PackUint2x32:
    case IR::Opcode::UnpackUint2x32:
    case IR::Opcode::ConvertS32F32:
    case IR::Opcode::ConvertU32F32:
    case IR::Opcode::ConvertF32S32:
    case IR::Opcode::ConvertF32U32:
    case IR::Opcode::ConvertF16F32:
    case IR::Opcode::ConvertF32F16:
    case IR::Opcode::CompositeConstructU32x2:
    case IR::Opcode::CompositeConstructU32x3:
    case IR::Opcode::CompositeConstructU32x4:
    case IR::Opcode::CompositeExtractU32x2:
    case IR::Opcode::CompositeExtractU32x3:
    case IR::Opcode::CompositeExtractU32x4:
    case IR::Opcode::CompositeInsertU32x2:
    case IR::Opcode::CompositeInsertU32x3:
    case IR::Opcode::CompositeInsertU32x4:
    case IR::Opcode::CompositeConstructF16x2:
    case IR::Opcode::CompositeConstructF16x3:
    case IR::Opcode::CompositeConstructF16x4:
    case IR::Opcode::CompositeExtractF16x2:
    case IR::Opcode::CompositeExtractF16x3:
    case IR::Opcode::CompositeExtractF16x4:
    case IR::Opcode::CompositeInsertF16x2:
    case IR::Opcode::CompositeInsertF16x3:
    case IR::Opcode::CompositeInsertF16x4:
    case IR::Opcode::CompositeConstructF32x2:
    case IR::Opcode::CompositeConstructF32x3:
    case IR::Opcode::CompositeConstructF32x4:
    case IR::Opcode::CompositeExtractF32x2:
    case IR::Opcode::CompositeExtractF32x3:
    case IR::Opcode::CompositeExtractF32x4:
    case IR::Opcode::CompositeInsertF32x2:
    case IR::Opcode::CompositeInsertF32x3:
    case IR::Opcode::CompositeInsertF32x4:
        return true;
    default:
        return false;
    }
}

struct ValKey {
    uint64_t bits;
    uint32_t tag; // 0 = SSA inst ptr, else 1 + static_cast<uint32_t>(IR::Type)

    bool operator<(const ValKey& o) const noexcept {
        return tag != o.tag ? tag < o.tag : bits < o.bits;
    }
};

bool EncodeValue(const IR::Value& raw, ValKey& out) noexcept {
    const IR::Value v = raw.Resolve();
    if (v.IsEmpty()) {
        return false;
    }
    if (!v.IsImmediate()) {
        IR::Inst* const p = v.Inst();
        if (IsUndefOpcode(p->GetOpcode())) {
            return false;
        }
        out.tag = 0;
        out.bits = reinterpret_cast<uintptr_t>(p);
        return true;
    }
    const IR::Type ty = v.Type();
    out.tag = 1u + static_cast<uint32_t>(ty);
    switch (ty) {
    case IR::Type::U1:
        out.bits = v.U1() ? 1u : 0u;
        return true;
    case IR::Type::U8:
        out.bits = v.U8();
        return true;
    case IR::Type::U16:
        out.bits = v.U16();
        return true;
    case IR::Type::U32:
        out.bits = v.U32();
        return true;
    case IR::Type::F32:
        out.bits = Common::BitCast<uint32_t>(v.F32());
        return true;
    case IR::Type::U64:
        out.bits = v.U64();
        return true;
    case IR::Type::F64:
        out.bits = Common::BitCast<uint64_t>(v.F64());
        return true;
    case IR::Type::Reg:
        out.bits = static_cast<uint64_t>(v.Reg());
        return true;
    case IR::Type::Pred:
        out.bits = static_cast<uint64_t>(v.Pred());
        return true;
    case IR::Type::Attribute:
        out.bits = static_cast<uint64_t>(v.Attribute());
        return true;
    case IR::Type::Patch:
        out.bits = static_cast<uint64_t>(v.Patch());
        return true;
    default:
        return false;
    }
}

// Returns false when an argument cannot be shared, such as an undefined value.
bool HashExpression(const IR::Inst& inst, uint32_t& hash) noexcept {
    std::array<ValKey, 5> args;
    const std::size_t num_args = inst.NumArgs();
    if (num_args > args.size()) {
        return false;
    }
    for (std::size_t i = 0; i < num_args; ++i) {
        if (!EncodeValue(inst.Arg(i), args[i])) {
            return false;
        }
    }
    const IR::Opcode op = inst.GetOpcode();
    if (num_args == 2 && args[1] < args[0] && IsCommutativeCseOpcode(op)) {
        std::swap(args[0], args[1]);
    }
    uint64_t h = static_cast<uint64_t>(op) * 0x9e3779b97f4a7c15ULL;
    h ^= (static_cast<uint64_t>(inst.Flags<uint32_t>()) << 16) ^ num_args;
    for (std::size_t i = 0; i < num_args; ++i) {
        h ^= args[i].bits + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= static_cast<uint64_t>(args[i].tag) * 0xbf58476d1ce4e5b9ULL;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    hash = static_cast<uint32_t>(h);
    return true;
}

// Both instructions passed HashExpression. Immediates compare by bits, so NaNs match themselves
// and the two zeros stay distinct.
bool SameExpression(const IR::Inst& a, const IR::Inst& b) {
    if (a.GetOpcode() != b.GetOpcode() || a.Flags<uint32_t>() != b.Flags<uint32_t>()) {
        return false;
    }
    const auto same = [&](std::size_t i, std::size_t j) {
        return a.Arg(i).Resolve() == b.Arg(j).Resolve();
    };
    const std::size_t num_args = a.NumArgs();
    std::size_t matching = 0;
    while (matching < num_args && same(matching, matching)) {
        ++matching;
    }
    return matching == num_args ||
           (num_args == 2 && IsCommutativeCseOpcode(a.GetOpcode()) && same(0, 1) && same(1, 0));
}

// Dominator scopes close in reverse insertion order. Each bucket is a chain of
// indices into the active scope stack, so leaving a scope needs no lookup.
// Entries only keep the hash: a hash match compares the instructions.
class ExpressionTable {
public:
    void Reset(std::size_t count) {
        const std::size_t capacity = std::bit_ceil(std::max<std::size_t>(32, count));
        entries.clear();
        entries.reserve(capacity);
        heads.assign(capacity, 0);
    }

    // Keep up to 320 KiB per compiler thread, enough for 16384 instructions.
    void TrimOversized() {
        constexpr std::size_t kMaxRetained = 16384;
        if (entries.capacity() > kMaxRetained) {
            std::vector<Entry>{}.swap(entries);
        } else {
            entries.clear();
        }
        if (heads.capacity() > kMaxRetained) {
            std::vector<uint32_t>{}.swap(heads);
        }
    }

    std::size_t Mark() const {
        return entries.size();
    }

    IR::Inst* FindOrInsert(uint32_t hash, IR::Inst* inst) {
        uint32_t& head = heads[hash & (heads.size() - 1)];
        for (uint32_t index = head; index != 0; index = entries[index - 1].previous) {
            const Entry& entry = entries[index - 1];
            if (entry.hash == hash && SameExpression(*entry.inst, *inst)) {
                return entry.inst;
            }
        }
        entries.push_back({inst, hash, head});
        head = static_cast<uint32_t>(entries.size());
        return nullptr;
    }

    void Restore(std::size_t mark) {
        while (entries.size() > mark) {
            const Entry& entry = entries.back();
            heads[entry.hash & (heads.size() - 1)] = entry.previous;
            entries.pop_back();
        }
    }

private:
    struct Entry {
        IR::Inst* inst;
        uint32_t hash;
        uint32_t previous;
    };
    std::vector<Entry> entries;
    std::vector<uint32_t> heads;
};

bool ProcessBlock(IR::Block* block, ExpressionTable& table, bool allow_input_attr) {
    bool mutated{false};
    for (IR::Inst& inst : block->Instructions()) {
        // Phi, Void and Identity are not eligible.
        if (!IsCseEligible(inst, allow_input_attr)) {
            continue;
        }
        uint32_t hash;
        if (!HashExpression(inst, hash)) {
            continue;
        }
        if (IR::Inst* const existing = table.FindOrInsert(hash, &inst)) {
            inst.ReplaceUsesWith(IR::Value{existing});
            mutated = true;
        }
    }
    return mutated;
}

} // namespace

void SsaCsePass(IR::Program& program) {
    const IR::BlockList& scan_blocks =
        program.syntax_list.empty() ? program.post_order_blocks : program.blocks;
    if (scan_blocks.empty()) {
        return;
    }
    thread_local ExpressionTable table;
    struct TableTrimGuard {
        ExpressionTable& ref;
        ~TableTrimGuard() {
            ref.TrimOversized();
        }
    } trim_guard{table};
    std::size_t total_insts = 0;
    for (const IR::Block* b : scan_blocks) {
        total_insts += b->size();
    }
    table.Reset(total_insts);

    const bool allow_input_attr = program.stage != Stage::TessellationControl;

    if (scan_blocks.size() == 1) {
        if (ProcessBlock(scan_blocks.front(), table, allow_input_attr)) {
            program.InvalidateIR();
        }
        return;
    }

    const IR::DominatorTree& dom{IR::GetDominatorTree(program)};
    if (dom.rpo_blocks.empty()) {
        return;
    }

    // Deep linear shaders must not consume the compiler thread's call stack.
    struct Frame {
        uint32_t block;
        std::size_t mark;
        uint32_t next_child;
        uint32_t end_child;
    };
    std::vector<Frame> stack;
    stack.reserve(dom.rpo_blocks.size());
    bool mutated{false};
    const auto enter = [&](uint32_t index) {
        stack.push_back({index, table.Mark(), dom.dom_child_offsets[index],
                         dom.dom_child_offsets[index + 1u]});
        if (ProcessBlock(dom.rpo_blocks[index], table, allow_input_attr)) {
            mutated = true;
        }
    };
    for (const uint32_t root : dom.roots) {
        enter(root);
        while (!stack.empty()) {
            Frame& frame = stack.back();
            if (frame.next_child < frame.end_child) {
                enter(dom.dom_child_indices[frame.next_child++]);
            } else {
                table.Restore(frame.mark);
                stack.pop_back();
            }
        }
    }
    if (mutated) {
        program.InvalidateIR();
    }
}

} // namespace Shader::Optimization
