// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <compare>
#include <memory>
#include <limits>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/container/flat_set.hpp>
#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "module_common/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/breadth_first_search.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/frontend/ir/visit_queue.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {
/// Address in constant buffers to the storage buffer descriptor
struct StorageBufferAddr {
    std::strong_ordering operator<=>(const StorageBufferAddr&) const noexcept = default;

    uint32_t index;
    uint32_t offset;
};

/// Block iterator to a global memory instruction and the storage buffer it uses
struct StorageInst {
    StorageBufferAddr storage_buffer;
    IR::Inst* inst;
    IR::Block* block;
};

/// Bias towards a certain range of constant buffers when looking for storage buffers
struct Bias {
    uint32_t index;
    uint32_t offset_begin;
    uint32_t offset_end;
    uint32_t alignment;
};

using boost::container::flat_set;
using boost::container::small_vector;
using StorageBufferSet =
    flat_set<StorageBufferAddr, std::less<StorageBufferAddr>, small_vector<StorageBufferAddr, 16>>;
using StorageInstVector = small_vector<StorageInst, 24>;
using StorageWritesSet =
    flat_set<StorageBufferAddr, std::less<StorageBufferAddr>, small_vector<StorageBufferAddr, 16>>;

struct TrackingResult {
    std::optional<StorageBufferAddr> buffer;
    bool indirect_pointer{};
};

/// What the structured branches around a block say about its conditions. A predicated load merges
/// the loaded pointer with a stale register; every use of it runs under the same predicate, so the
/// stale side of the merge never reaches the use.
class BranchFacts {
public:
    static constexpr uint32_t NONE = ~0u;

    explicit BranchFacts(const IR::Program& program) {
        using Type = IR::AbstractSyntaxNode::Type;
        std::vector<uint32_t> enclosing;
        uint32_t current{NONE};
        const IR::Block* last{};
        for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
            switch (node.type) {
            case Type::Block: {
                last = node.data.block;
                const uint32_t order{static_cast<uint32_t>(blocks.size())};
                blocks.emplace(last, BlockFacts{.order = order, .facts = current, .not_taken = NONE});
                for (const IR::Inst& inst : last->Instructions()) {
                    if (inst.GetOpcode() == IR::Opcode::Phi) {
                        phi_orders.emplace(&inst, order);
                    }
                }
                break;
            }
            case Type::If: {
                const uint32_t outer{current};
                enclosing.push_back(outer);
                const std::optional<Fact> taken{Normalize(node.data.if_node.cond)};
                if (!taken) {
                    break;
                }
                current = Add({.cond = taken->cond, .value = taken->value, .outer = outer});
                if (last) {
                    blocks.at(last).not_taken =
                        Add({.cond = taken->cond, .value = !taken->value, .outer = outer});
                }
                break;
            }
            case Type::EndIf:
                if (enclosing.empty()) {
                    // Not structured the expected way: claim nothing
                    blocks.clear();
                    return;
                }
                current = enclosing.back();
                enclosing.pop_back();
                break;
            default:
                break;
            }
        }
    }

    /// The conditions known in a block, to pass to NeverReaches
    [[nodiscard]] uint32_t Known(const IR::Block* block) const {
        const std::unordered_map<const IR::Block*, BlockFacts>::const_iterator it{blocks.find(block)};
        return it != blocks.end() ? it->second.facts : NONE;
    }

    /// True for a merge of forward branches only. The conditions of a loop change between its
    /// iterations, so nothing can be said about values that cross a loop header.
    [[nodiscard]] bool IsForwardMerge(const IR::Inst* phi) const {
        const std::unordered_map<const IR::Inst*, uint32_t>::const_iterator order{phi_orders.find(phi)};
        if (order == phi_orders.end()) {
            return false;
        }
        for (size_t arg = 0; arg < phi->NumArgs(); ++arg) {
            const std::unordered_map<const IR::Block*, BlockFacts>::const_iterator from{blocks.find(phi->PhiBlock(arg))};
            if (from == blocks.end() || from->second.order >= order->second) {
                return false;
            }
        }
        return true;
    }

    /// True when a use under the known conditions never sees the value a merge takes from a block
    [[nodiscard]] bool NeverReaches(const IR::Block* from, uint32_t known) const {
        const std::unordered_map<const IR::Block*, BlockFacts>::const_iterator it{blocks.find(from)};
        if (it == blocks.end()) {
            return false;
        }
        const uint32_t not_taken{it->second.not_taken};
        for (uint32_t edge = not_taken != NONE ? not_taken : it->second.facts; edge != NONE;
             edge = facts[edge].outer) {
            for (uint32_t use = known; use != NONE; use = facts[use].outer) {
                if (facts[edge].cond == facts[use].cond && facts[edge].value != facts[use].value) {
                    return true;
                }
            }
        }
        return false;
    }

private:
    struct Fact {
        const IR::Inst* cond;
        bool value;
        uint32_t outer;
    };
    struct BlockFacts {
        uint32_t order;
        uint32_t facts;     ///< Conditions that hold in the block
        uint32_t not_taken; ///< Conditions that hold when it skips the branch that ends it
    };

    static std::optional<Fact> Normalize(const IR::U1& condition) {
        IR::Value cond{condition};
        bool value{true};
        while (!cond.IsImmediate()) {
            const IR::Inst* const inst{cond.InstRecursive()};
            if (inst->GetOpcode() == IR::Opcode::LogicalNot) {
                value = !value;
            } else if (inst->GetOpcode() != IR::Opcode::ConditionRef) {
                return Fact{.cond = inst, .value = value, .outer = NONE};
            }
            cond = inst->Arg(0);
        }
        return std::nullopt;
    }

    uint32_t Add(const Fact& fact) {
        facts.push_back(fact);
        return static_cast<uint32_t>(facts.size() - 1);
    }

    std::vector<Fact> facts;
    std::unordered_map<const IR::Block*, BlockFacts> blocks;
    std::unordered_map<const IR::Inst*, uint32_t> phi_orders;
};

struct StorageInfo {
    explicit StorageInfo(const IR::Program& program_) : program{program_} {}

    /// Only shaders with an address the plain tracking gives up on need them
    const BranchFacts& Branches() {
        if (!branches) {
            branches.emplace(program);
        }
        return *branches;
    }

    const IR::Program& program;
    std::optional<BranchFacts> branches;
    StorageBufferSet set;
    StorageInstVector to_replace;
    StorageWritesSet writes;
    // Collection does not mutate the IR. Cache complete tracking results per
    // root and bias, including why a search must keep the global-memory path.
    std::unordered_map<const IR::Inst*, TrackingResult> biased_tracks;
    std::unordered_map<const IR::Inst*, TrackingResult> unbiased_tracks;
    /// Results that hold only under the conditions of the access
    std::map<std::pair<const IR::Inst*, uint32_t>, std::optional<StorageBufferAddr>> guarded_tracks;
    /// Accesses through pointers loaded from a storage buffer stay global and are searched in
    /// the pointer windows the host binds (HostTranslateInfo::support_pointer_windows)
    bool pointer_windows{};
    StorageBufferSet pointer_tables;
};

/// Returns true when the instruction is a global memory instruction
bool IsGlobalMemory(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicCompareExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicCompareExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicCompareExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return true;
    default:
        return false;
    }
}

/// Returns true when the instruction is a global memory instruction
bool IsGlobalMemoryWrite(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicCompareExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicCompareExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicCompareExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return true;
    default:
        return false;
    }
}

/// Converts a global memory opcode to its storage buffer equivalent
IR::Opcode GlobalToStorage(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::LoadGlobalS8:
        return IR::Opcode::LoadStorageS8;
    case IR::Opcode::LoadGlobalU8:
        return IR::Opcode::LoadStorageU8;
    case IR::Opcode::LoadGlobalS16:
        return IR::Opcode::LoadStorageS16;
    case IR::Opcode::LoadGlobalU16:
        return IR::Opcode::LoadStorageU16;
    case IR::Opcode::LoadGlobal32:
        return IR::Opcode::LoadStorage32;
    case IR::Opcode::LoadGlobal64:
        return IR::Opcode::LoadStorage64;
    case IR::Opcode::LoadGlobal128:
        return IR::Opcode::LoadStorage128;
    case IR::Opcode::WriteGlobalS8:
        return IR::Opcode::WriteStorageS8;
    case IR::Opcode::WriteGlobalU8:
        return IR::Opcode::WriteStorageU8;
    case IR::Opcode::WriteGlobalS16:
        return IR::Opcode::WriteStorageS16;
    case IR::Opcode::WriteGlobalU16:
        return IR::Opcode::WriteStorageU16;
    case IR::Opcode::WriteGlobal32:
        return IR::Opcode::WriteStorage32;
    case IR::Opcode::WriteGlobal64:
        return IR::Opcode::WriteStorage64;
    case IR::Opcode::WriteGlobal128:
        return IR::Opcode::WriteStorage128;
    case IR::Opcode::GlobalAtomicIAdd32:
        return IR::Opcode::StorageAtomicIAdd32;
    case IR::Opcode::GlobalAtomicSMin32:
        return IR::Opcode::StorageAtomicSMin32;
    case IR::Opcode::GlobalAtomicUMin32:
        return IR::Opcode::StorageAtomicUMin32;
    case IR::Opcode::GlobalAtomicSMax32:
        return IR::Opcode::StorageAtomicSMax32;
    case IR::Opcode::GlobalAtomicUMax32:
        return IR::Opcode::StorageAtomicUMax32;
    case IR::Opcode::GlobalAtomicInc32:
        return IR::Opcode::StorageAtomicInc32;
    case IR::Opcode::GlobalAtomicDec32:
        return IR::Opcode::StorageAtomicDec32;
    case IR::Opcode::GlobalAtomicAnd32:
        return IR::Opcode::StorageAtomicAnd32;
    case IR::Opcode::GlobalAtomicOr32:
        return IR::Opcode::StorageAtomicOr32;
    case IR::Opcode::GlobalAtomicXor32:
        return IR::Opcode::StorageAtomicXor32;
    case IR::Opcode::GlobalAtomicExchange32:
        return IR::Opcode::StorageAtomicExchange32;
    case IR::Opcode::GlobalAtomicCompareExchange32:
        return IR::Opcode::StorageAtomicCompareExchange32;
    case IR::Opcode::GlobalAtomicIAdd64:
        return IR::Opcode::StorageAtomicIAdd64;
    case IR::Opcode::GlobalAtomicSMin64:
        return IR::Opcode::StorageAtomicSMin64;
    case IR::Opcode::GlobalAtomicUMin64:
        return IR::Opcode::StorageAtomicUMin64;
    case IR::Opcode::GlobalAtomicSMax64:
        return IR::Opcode::StorageAtomicSMax64;
    case IR::Opcode::GlobalAtomicUMax64:
        return IR::Opcode::StorageAtomicUMax64;
    case IR::Opcode::GlobalAtomicAnd64:
        return IR::Opcode::StorageAtomicAnd64;
    case IR::Opcode::GlobalAtomicOr64:
        return IR::Opcode::StorageAtomicOr64;
    case IR::Opcode::GlobalAtomicXor64:
        return IR::Opcode::StorageAtomicXor64;
    case IR::Opcode::GlobalAtomicExchange64:
        return IR::Opcode::StorageAtomicExchange64;
    case IR::Opcode::GlobalAtomicCompareExchange64:
        return IR::Opcode::StorageAtomicCompareExchange64;
    case IR::Opcode::GlobalAtomicIAdd32x2:
        return IR::Opcode::StorageAtomicIAdd32x2;
    case IR::Opcode::GlobalAtomicSMin32x2:
        return IR::Opcode::StorageAtomicSMin32x2;
    case IR::Opcode::GlobalAtomicUMin32x2:
        return IR::Opcode::StorageAtomicUMin32x2;
    case IR::Opcode::GlobalAtomicSMax32x2:
        return IR::Opcode::StorageAtomicSMax32x2;
    case IR::Opcode::GlobalAtomicUMax32x2:
        return IR::Opcode::StorageAtomicUMax32x2;
    case IR::Opcode::GlobalAtomicAnd32x2:
        return IR::Opcode::StorageAtomicAnd32x2;
    case IR::Opcode::GlobalAtomicOr32x2:
        return IR::Opcode::StorageAtomicOr32x2;
    case IR::Opcode::GlobalAtomicXor32x2:
        return IR::Opcode::StorageAtomicXor32x2;
    case IR::Opcode::GlobalAtomicExchange32x2:
        return IR::Opcode::StorageAtomicExchange32x2;
    case IR::Opcode::GlobalAtomicCompareExchange32x2:
        return IR::Opcode::StorageAtomicCompareExchange32x2;
    case IR::Opcode::GlobalAtomicAddF32:
        return IR::Opcode::StorageAtomicAddF32;
    case IR::Opcode::GlobalAtomicAddF16x2:
        return IR::Opcode::StorageAtomicAddF16x2;
    case IR::Opcode::GlobalAtomicMinF16x2:
        return IR::Opcode::StorageAtomicMinF16x2;
    case IR::Opcode::GlobalAtomicMaxF16x2:
        return IR::Opcode::StorageAtomicMaxF16x2;
    case IR::Opcode::GlobalAtomicAddF32x2:
        return IR::Opcode::StorageAtomicAddF32x2;
    case IR::Opcode::GlobalAtomicMinF32x2:
        return IR::Opcode::StorageAtomicMinF32x2;
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return IR::Opcode::StorageAtomicMaxF32x2;
    default:
        throw InvalidArgument("Invalid global memory opcode {}", opcode);
    }
}

/// Returns true when a storage buffer address satisfies a bias
bool MeetsBias(const StorageBufferAddr& storage_buffer, const Bias& bias) noexcept {
    return storage_buffer.index == bias.index && storage_buffer.offset >= bias.offset_begin &&
           storage_buffer.offset < bias.offset_end;
}

struct LowAddrInfo {
    IR::U32 value;
    int32_t imm_offset;
};

/// Tries to track the first 32-bits of a global memory instruction
std::optional<LowAddrInfo> TrackLowAddress(IR::Inst* inst) {
    // The first argument is the low level GPU pointer to the global memory instruction
    const IR::Value addr{inst->Arg(0)};
    if (addr.IsImmediate()) {
        // Not much we can do if it's an immediate
        return std::nullopt;
    }
    // This address is expected to either be a PackUint2x32, a IAdd64, or a CompositeConstructU32x2
    IR::Inst* addr_inst{addr.InstRecursive()};
    int32_t imm_offset{0};
    if (addr_inst->GetOpcode() == IR::Opcode::IAdd64) {
        // If it's an IAdd64, get the immediate offset it is applying and grab the address
        // instruction. This expects for the instruction to be canonicalized having the address on
        // the first argument and the immediate offset on the second one.
        const IR::U64 imm_offset_value{addr_inst->Arg(1)};
        if (!imm_offset_value.IsImmediate()) {
            return std::nullopt;
        }
        // An offset that does not fit 32 bits would be cut to another value and rebase the
        // access at the wrong place in its storage buffer: keep such an access global.
        const int64_t offset = static_cast<int64_t>(imm_offset_value.U64());
        if (offset < int64_t{std::numeric_limits<int32_t>::min()} ||
            offset > int64_t{std::numeric_limits<int32_t>::max()}) {
            return std::nullopt;
        }
        imm_offset = static_cast<int32_t>(offset);
        const IR::U64 iadd_addr{addr_inst->Arg(0)};
        if (iadd_addr.IsImmediate()) {
            return std::nullopt;
        }
        addr_inst = iadd_addr.InstRecursive();
    }
    // With IAdd64 handled, now PackUint2x32 is expected
    if (addr_inst->GetOpcode() == IR::Opcode::PackUint2x32) {
        // PackUint2x32 is expected to be generated from a vector
        const IR::Value vector{addr_inst->Arg(0)};
        if (vector.IsImmediate()) {
            return std::nullopt;
        }
        addr_inst = vector.InstRecursive();
    }
    // The vector is expected to be a CompositeConstructU32x2
    if (addr_inst->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
        return std::nullopt;
    }
    // Grab the first argument from the CompositeConstructU32x2, this is the low address.
    return LowAddrInfo{
        .value{IR::U32{addr_inst->Arg(0)}},
        .imm_offset = imm_offset,
    };
}

/// Memory reads produce a value unrelated to the address used to locate it.
bool IsIndirectPointerLoad(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
    case IR::Opcode::LoadStorageS8:
    case IR::Opcode::LoadStorageU8:
    case IR::Opcode::LoadStorageS16:
    case IR::Opcode::LoadStorageU16:
    case IR::Opcode::LoadStorage32:
    case IR::Opcode::LoadStorage64:
    case IR::Opcode::LoadStorage128:
    case IR::Opcode::LoadSharedS8:
    case IR::Opcode::LoadSharedU8:
    case IR::Opcode::LoadSharedS16:
    case IR::Opcode::LoadSharedU16:
    case IR::Opcode::LoadSharedU32:
    case IR::Opcode::LoadSharedU64:
    case IR::Opcode::LoadSharedU128:
    case IR::Opcode::LoadLocal:
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
    case IR::Opcode::GetCbufF32:
        return true;
    default:
        return false;
    }
}

struct TrackingState {
    using Selections = std::unordered_map<const IR::Inst*, std::optional<StorageBufferAddr>>;
    Selections selections;
    Selections guarded_selections; ///< Found with the help of branches
    std::unordered_set<const IR::Inst*> active;
    /// Conditions known where the address is used, null to consider every side of a merge
    const BranchFacts* branches{};
    uint32_t known{BranchFacts::NONE};
};

/// Tries to track a base without crossing pointer loads or choosing one side of a merge.
std::optional<StorageBufferAddr> TrackImpl(const IR::Value& value, const Bias* bias,
                                         bool* indirect_pointer, TrackingState& state) {
    const auto pred{[bias](const IR::Inst* inst) -> std::optional<StorageBufferAddr> {
        if (inst->GetOpcode() != IR::Opcode::GetCbufU32 &&
            inst->GetOpcode() != IR::Opcode::GetCbufU32x2) {
            return std::nullopt;
        }
        const IR::Value index{inst->Arg(0)};
        const IR::Value offset{inst->Arg(1)};
        if (!index.IsImmediate()) {
            // Definitely not a storage buffer if it's read from a
            // non-immediate index
            return std::nullopt;
        }
        if (!offset.IsImmediate()) {
            // TODO: Support SSBO arrays
            return std::nullopt;
        }
        const StorageBufferAddr storage_buffer{
            .index = index.U32(),
            .offset = offset.U32(),
        };
        const uint32_t alignment{bias ? bias->alignment : 8U};
        if (!Common::IsAligned(storage_buffer.offset, alignment)) {
            // The SSBO pointer has to be aligned
            return std::nullopt;
        }
        if (bias && !MeetsBias(storage_buffer, *bias)) {
            // We have to blacklist some addresses in case we wrongly
            // point to them
            return std::nullopt;
        }
        return storage_buffer;
    }};
    if (value.IsImmediate()) {
        return std::nullopt;
    }
    IR::VisitQueue<IR::Inst> pending;
    const auto enqueue = [&](const IR::Value& arg) {
        if (!arg.IsImmediate()) {
            pending.Push(arg.InstRecursive());
        }
    };
    enqueue(value);
    while (!pending.Empty()) {
        const IR::Inst* inst = pending.Pop();
        if (const auto result = pred(inst)) return result;
        if (inst->GetOpcode() == IR::Opcode::SelectU32 || inst->GetOpcode() == IR::Opcode::Phi) {
            TrackingState::Selections& selections =
                state.branches ? state.guarded_selections : state.selections;
            TrackingState::Selections::iterator cached = selections.find(inst);
            if (cached == selections.end()) {
                // Cyclic/very deep SSA merges remain on the global-memory path.
                if (state.active.size() >= 64 || !state.active.insert(inst).second) {
                    if (indirect_pointer) *indirect_pointer = true;
                    continue;
                }
                std::optional<StorageBufferAddr> common;
                bool mismatch = false;
                const bool is_phi = inst->GetOpcode() == IR::Opcode::Phi;
                const BranchFacts* const branches = state.branches;
                if (is_phi && branches && !branches->IsForwardMerge(inst)) {
                    state.branches = nullptr;
                }
                const size_t begin = inst->GetOpcode() == IR::Opcode::SelectU32 ? 1 : 0;
                for (size_t arg = begin; arg < inst->NumArgs(); ++arg) {
                    const IR::Value& incoming = inst->Arg(arg);
                    // Phi(base, self) preserves the incoming pointer across the loop.
                    // Ignore only identity copies of this exact phi; arithmetic,
                    // mutually recursive merges and loaded pointers remain conservative.
                    // At least one non-self incoming edge must establish a common base.
                    if (is_phi && !incoming.IsImmediate() && incoming.InstRecursive() == inst) {
                        continue;
                    }
                    if (is_phi && state.branches &&
                        state.branches->NeverReaches(inst->PhiBlock(arg), state.known)) {
                        continue;
                    }
                    const std::optional<StorageBufferAddr> branch = TrackImpl(incoming, bias, indirect_pointer, state);
                    if (!branch || (common && *common != *branch)) {
                        mismatch = true;
                        break;
                    }
                    common = branch;
                }
                state.branches = branches;
                state.active.erase(inst);
                cached = selections.emplace(inst, mismatch ? std::nullopt : common).first;
            }
            if (cached->second) return cached->second;
            if (indirect_pointer) *indirect_pointer = true;
            // A separate additive base may still be present in the pending queue.
            continue;
        }
        if (IsIndirectPointerLoad(inst->GetOpcode())) {
            // Its address describes where the pointer is stored, not where it points.
            // Following that address can wrongly select an unrelated storage buffer.
            if (indirect_pointer) *indirect_pointer = true;
            continue;
        }
        if (inst->GetOpcode() == IR::Opcode::GetCbufU32 ||
            inst->GetOpcode() == IR::Opcode::GetCbufU32x2) {
            // A dynamically indexed descriptor cannot be identified by tracking its index.
            continue;
        }
        for (size_t arg = inst->NumArgs(); arg--;) enqueue(inst->Arg(arg));
    }
    return std::nullopt;
}

std::optional<StorageBufferAddr> Track(const IR::Value& value, const Bias* bias,
                                     bool* indirect_pointer = nullptr,
                                     const BranchFacts* branches = nullptr,
                                     uint32_t known = BranchFacts::NONE) {
    TrackingState state;
    state.branches = branches;
    state.known = known;
    return TrackImpl(value, bias, indirect_pointer, state);
}

// NVN puts storage buffers in a specific range, we have to bias towards these addresses to
// avoid getting false positives
constexpr Bias nvn_bias{
    .index = 0,
    .offset_begin = 0x110,
    .offset_end = 0x610,
    .alignment = 16,
};

/// The storage buffer a global access's address was loaded from, when that address is a pointer
/// read from memory rather than an offset into a storage buffer
std::optional<StorageBufferAddr> TrackPointerTable(const IR::U32& low_addr) {
    const std::optional pointer_load{
        IR::BreadthFirstSearch(low_addr, [](const IR::Inst* inst) -> std::optional<IR::Inst*> {
            if (IsGlobalMemory(*inst) && !IsGlobalMemoryWrite(*inst)) {
                return const_cast<IR::Inst*>(inst);
            }
            return std::nullopt;
        })};
    if (!pointer_load) {
        return std::nullopt;
    }
    const std::optional<LowAddrInfo> table_addr{TrackLowAddress(*pointer_load)};
    if (!table_addr) {
        return std::nullopt;
    }
    if (const std::optional table{Track(table_addr->value, &nvn_bias)}) {
        return table;
    }
    return Track(table_addr->value, nullptr);
}

/// Tracks an address again without the merge sides the branches around its use rule out.
/// DOOM Eternal loads the pointer to its particle counters under the predicate of the first
/// invocation and clears them under the same one: the clears were dropped, the counts grew past
/// their limits and no GPU particle was drawn.
std::optional<StorageBufferAddr> TrackUnderBranches(const IR::Block& block, const IR::U32& low_addr,
                                                    StorageInfo& info) {
    const BranchFacts& branches{info.Branches()};
    const uint32_t known{branches.Known(&block)};
    if (known == BranchFacts::NONE || low_addr.IsImmediate()) {
        return std::nullopt;
    }
    const auto [it, is_new]{info.guarded_tracks.try_emplace({low_addr.InstRecursive(), known})};
    if (is_new) {
        it->second = Track(low_addr, &nvn_bias, nullptr, &branches, known);
        if (!it->second) {
            it->second = Track(low_addr, nullptr, nullptr, &branches, known);
        }
    }
    return it->second;
}

/// Collects the storage buffer used by a global memory instruction and the instruction itself
void CollectStorageBuffers(IR::Block& block, IR::Inst& inst, StorageInfo& info) {
    // Track the low address of the instruction
    const std::optional<LowAddrInfo> low_addr_info{TrackLowAddress(&inst)};
    if (!low_addr_info) {
        // Failed to track the low address, use NVN fallbacks
        return;
    }
    // First try to find storage buffers in the NVN address
    const IR::U32 low_addr{low_addr_info->value};
    const auto cached_track = [&](const Bias* bias, auto& cache) {
        const auto track = [&] {
            TrackingResult result;
            result.buffer = Track(low_addr, bias, &result.indirect_pointer);
            return result;
        };
        if (low_addr.IsImmediate()) {
            return track();
        }
        const IR::Inst* const root{low_addr.InstRecursive()};
        if (const auto found = cache.find(root); found != cache.end()) {
            return found->second;
        }
        const TrackingResult result = track();
        cache.emplace(root, result);
        return result;
    };
    std::optional<StorageBufferAddr> storage_buffer{
        cached_track(&nvn_bias, info.biased_tracks).buffer};
    if (!storage_buffer) {
        // If it fails, track without a bias
        const TrackingResult unbiased = cached_track(nullptr, info.unbiased_tracks);
        const bool indirect_pointer = unbiased.indirect_pointer;
        storage_buffer = unbiased.buffer;
        if (!storage_buffer && indirect_pointer) {
            storage_buffer = TrackUnderBranches(block, low_addr, info);
        }
        if (!storage_buffer) {
            // Nintendo Switch Sports resets its indirect draw arguments through pointers loaded
            // from a table, a storage buffer: no bound buffer holds them, so the fallbacks alone
            // dropped every reset and the counts grew until a draw hung the GPU. The host binds
            // windows over what the table points to, and the access searches them.
            if (indirect_pointer && info.pointer_windows) {
                if (const std::optional table{TrackPointerTable(low_addr)}) {
                    info.pointer_tables.insert(*table);
                    return;
                }
            }
            // If that also fails, use NVN fallbacks
            if (indirect_pointer) {
                LOG_INFO(Shader, "Storage buffer pointer loaded from memory; "
                                 "using runtime global memory lookup");
            } else {
                LOG_WARNING(Shader, "Storage buffer failed to track, using global memory fallbacks");
            }
            return;
        }
        LOG_WARNING(Shader, "Storage buffer tracked without bias, index {} offset {}",
                    storage_buffer->index, storage_buffer->offset);
    }
    if (info.set.size() >= Info::MAX_SSBOS && !info.set.contains(*storage_buffer)) {
        LOG_WARNING(Shader, "Too many storage buffers, using global memory fallbacks");
        return;
    }
    // Collect storage buffer and the instruction
    if (IsGlobalMemoryWrite(inst)) {
        info.writes.insert(*storage_buffer);
    }
    info.set.insert(*storage_buffer);
    info.to_replace.push_back(StorageInst{
        .storage_buffer{*storage_buffer},
        .inst = &inst,
        .block = &block,
    });
}

/// Returns the offset in indices (not bytes) for an equivalent storage instruction
IR::U32 StorageOffset(IR::Block& block, IR::Inst& inst, StorageBufferAddr buffer, uint32_t alignment) {
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    IR::U32 offset;
    if (const std::optional<LowAddrInfo> low_addr{TrackLowAddress(&inst)}) {
        offset = low_addr->value;
        if (low_addr->imm_offset != 0) {
            offset = ir.IAdd(offset, ir.Imm32(low_addr->imm_offset));
        }
    } else {
        offset = ir.UConvert(32, IR::U64{inst.Arg(0)});
    }
    // Subtract the least significant 32 bits from the guest offset. The result is the storage
    // buffer offset in bytes.
    IR::U32 low_cbuf{ir.GetCbuf(ir.Imm32(buffer.index), ir.Imm32(buffer.offset))};

    // Align the offset base to match the host alignment requirements
    low_cbuf = ir.BitwiseAnd(low_cbuf, ir.Imm32(~(alignment - 1U)));
    return ir.ISub(offset, low_cbuf);
}

/// Replace a global memory load instruction with its storage buffer equivalent
void ReplaceLoad(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                 const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const IR::Block::iterator it{IR::Block::InstructionList::s_iterator_to(inst)};
    const IR::Value value{&*block.PrependNewInst(it, new_opcode, {storage_index, offset})};
    inst.ReplaceUsesWith(value);
}

/// Replace a global memory write instruction with its storage buffer equivalent
void ReplaceWrite(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                  const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const IR::Block::iterator it{IR::Block::InstructionList::s_iterator_to(inst)};
    block.PrependNewInst(it, new_opcode, {storage_index, offset, inst.Arg(1)});
    inst.Invalidate();
}

/// Replace an atomic operation on global memory instruction with its storage buffer equivalent
void ReplaceAtomic(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                   const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const IR::Block::iterator it{IR::Block::InstructionList::s_iterator_to(inst)};
    const IR::Value value{
        &*block.PrependNewInst(it, new_opcode, {storage_index, offset, inst.Arg(1)})};
    inst.ReplaceUsesWith(value);
}

void ReplaceAtomicCompareExchange(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                                  const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const IR::Block::iterator it{IR::Block::InstructionList::s_iterator_to(inst)};
    const IR::Value value{&*block.PrependNewInst(
        it, new_opcode, {storage_index, offset, inst.Arg(1), inst.Arg(2)})};
    inst.ReplaceUsesWith(value);
}

/// Replace a global memory instruction with its storage buffer equivalent
void Replace(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
             const IR::U32& offset) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
        return ReplaceLoad(block, inst, storage_index, offset);
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
        return ReplaceWrite(block, inst, storage_index, offset);
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return ReplaceAtomic(block, inst, storage_index, offset);
    case IR::Opcode::GlobalAtomicCompareExchange32:
    case IR::Opcode::GlobalAtomicCompareExchange64:
    case IR::Opcode::GlobalAtomicCompareExchange32x2:
        return ReplaceAtomicCompareExchange(block, inst, storage_index, offset);
    default:
        throw InvalidArgument("Invalid global memory opcode {}", inst.GetOpcode());
    }
}
} // Anonymous namespace

void GlobalMemoryToStorageBufferPass(IR::Program& program, const HostTranslateInfo& host_info) {
    StorageInfo info{program};
    info.pointer_windows = host_info.support_pointer_windows && program.stage != Stage::Compute;
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (!IsGlobalMemory(inst)) {
                continue;
            }
            CollectStorageBuffers(*block, inst, info);
        }
    }
    for (const StorageBufferAddr& table : info.pointer_tables) {
        boost::container::static_vector<PointerTableDescriptor, 4>& tables{program.info.pointer_table_descriptors};
        if (tables.size() == tables.capacity()) {
            LOG_WARNING(Shader, "Too many pointer tables, ignoring cbuf{}+{:#x}", table.index,
                        table.offset);
            continue;
        }
        tables.push_back({.cbuf_index = table.index, .cbuf_offset = table.offset});
        program.info.uses_pointer_windows = true;
    }
    for (const StorageBufferAddr& storage_buffer : info.set) {
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = storage_buffer.index,
            .cbuf_offset = storage_buffer.offset,
            .count = 1,
            .is_written = info.writes.contains(storage_buffer),
        });
    }
    for (const StorageInst& storage_inst : info.to_replace) {
        const StorageBufferAddr storage_buffer{storage_inst.storage_buffer};
        const StorageBufferSet::iterator it{info.set.find(storage_inst.storage_buffer)};
        const IR::U32 index{IR::Value{static_cast<uint32_t>(info.set.index_of(it))}};
        IR::Block* const block{storage_inst.block};
        IR::Inst* const inst{storage_inst.inst};
        const IR::U32 offset{
            StorageOffset(*block, *inst, storage_buffer, host_info.min_ssbo_alignment)};
        Replace(*block, *inst, index, offset);
    }
    if (!info.to_replace.empty()) {
        program.InvalidateIR();
    }
}

template <typename Descriptors, typename Descriptor, typename Func>
static uint32_t Add(Descriptors& descriptors, const Descriptor& desc, Func&& pred) {
    // TODO: Handle arrays
    const auto it{std::ranges::find_if(descriptors, pred)};
    if (it != descriptors.end()) {
        return static_cast<uint32_t>(std::distance(descriptors.begin(), it));
    }
    descriptors.push_back(desc);
    return static_cast<uint32_t>(descriptors.size()) - 1;
}

void AddNVNStorageBuffers(Info& info) {
    if (!info.uses_global_memory) {
        return;
    }
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descs{
        info.storage_buffers_descriptors};
    for (size_t nvn_index = 0; nvn_index < info.nvn_buffer_used.size(); ++nvn_index) {
        if (!info.nvn_buffer_used[nvn_index]) {
            continue;
        }
        const uint32_t offset{NvnStorageBufferOffset(info, nvn_index)};
        const boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>::iterator it{std::ranges::find_if(descs, [offset](const StorageBufferDescriptor& desc) {
            return desc.cbuf_index == Info::NVN_STORAGE_BUFFER_CBUF_INDEX &&
                   desc.cbuf_offset == offset;
        })};
        if (it != descs.end()) {
            if (!it->is_written) {
                it->untracked_writes_only = info.stores_global_memory;
            }
            it->is_written |= info.stores_global_memory;
            continue;
        }
        if (descs.size() == descs.capacity()) {
            LOG_WARNING(Shader, "No storage buffer binding left for NVN offset {:#x}", offset);
            continue;
        }
        descs.push_back({
            .cbuf_index = Info::NVN_STORAGE_BUFFER_CBUF_INDEX,
            .cbuf_offset = offset,
            .count = 1,
            .is_written = info.stores_global_memory,
            .untracked_writes_only = info.stores_global_memory,
        });
    }
    // Include the fallback descriptors too. Outside the NVN table only the address is read.
    for (const StorageBufferDescriptor& desc : descs) {
        const uint32_t bytes = StorageBufferDescriptor::HasDeclaredSize(desc.cbuf_index, desc.cbuf_offset)
                                   ? 12U : 8U;
        uint32_t& used_size = info.constant_buffer_used_sizes[desc.cbuf_index];
        used_size = std::max(used_size, desc.cbuf_offset + bytes);
    }
}

void JoinStorageInfo(Info& base, Info& source) {
    boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>& descriptors = base.storage_buffers_descriptors;
    for (StorageBufferDescriptor& desc : source.storage_buffers_descriptors) {
        boost::container::static_vector<StorageBufferDescriptor, Info::MAX_SSBOS>::iterator it{std::ranges::find_if(descriptors, [&desc](const auto& existing) {
            return desc.cbuf_index == existing.cbuf_index &&
                   desc.cbuf_offset == existing.cbuf_offset && desc.count == existing.count &&
                   desc.is_pointer_window == existing.is_pointer_window;
        })};
        if (it != descriptors.end()) {
            const bool written_directly = (it->is_written && !it->untracked_writes_only) ||
                                          (desc.is_written && !desc.untracked_writes_only);
            const bool lhs_written = it->is_written;
            const bool rhs_written = desc.is_written;
            it->is_written |= desc.is_written;
            it->untracked_writes_only = it->is_written && !written_directly;
            if (it->untracked_writes_only) {
                it->write_range = {};
            } else if (lhs_written && rhs_written) {
                if (it->write_range.bounded && desc.write_range.bounded) {
                    it->write_range.begin = std::min(it->write_range.begin, desc.write_range.begin);
                    it->write_range.end = std::max(it->write_range.end, desc.write_range.end);
                } else {
                    it->write_range = {};
                }
            } else if (rhs_written) {
                it->write_range = desc.write_range;
            }
            continue;
        }
        if (descriptors.size() == descriptors.capacity()) {
            // Unlike an optional fallback, a translated instruction already refers to this slot.
            throw NotImplementedException("Dual vertex program exceeds the storage buffer limit");
        }
        descriptors.push_back(desc);
    }
    for (const PointerTableDescriptor& table : source.pointer_table_descriptors) {
        boost::container::static_vector<PointerTableDescriptor, 4>& tables{base.pointer_table_descriptors};
        if (std::ranges::find(tables, table) == tables.end() && tables.size() < tables.capacity()) {
            tables.push_back(table);
        }
    }
    base.uses_pointer_windows |= source.uses_pointer_windows;
}

} // namespace Shader::Optimization
