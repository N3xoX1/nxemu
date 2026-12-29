// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Turns Maxwell3D registers into GPU IR blocks and commands: the only place that knows how
// Maxwell encodes what they hold. Blocks come in filled with zeroes.

#include <array>
#include <cstdint>
#include <optional>

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/control_command.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"
#include "yuzu_video_core/ir/transfer_command.h"

namespace VideoCommon::IR {

using MaxwellRegs = Tegra::Engines::Maxwell3D::Regs;

/// Programs named before, so most blocks name theirs without the table's lock
struct ProgramNames {
    struct Entry {
        ProgramSource source;
        ProgramHandle handle; ///< 0 for an empty entry
    };
    ProgramHandle Find(const ProgramSource& program, ProgramTable& table) {
        Entry& name = entries[ProgramHash(program) % entries.size()];
        if (name.handle == 0 || name.source != program) {
            name = {program, table.Handle(program)};
        }
        return name.handle;
    }

    std::array<Entry, ProgramsBlock::Count> last{}; ///< the program of each stage
    std::array<Entry, 1024> entries{};
};

/// What blocks are made from
struct LoweringSource {
    const MaxwellRegs& regs;
    ProgramTable& program_table;
    ProgramNames& program_names;

    /// All the blocks but the programs one only need the registers
    operator const MaxwellRegs&() const {
        return regs;
    }
};

ClearCommand LowerClear(const MaxwellRegs& regs, std::uint32_t layers);
DrawTextureCommand LowerDrawTexture(const MaxwellRegs& regs);
Predicate LowerPredicate(const MaxwellRegs& regs);
/// All but the session
FeedbackState LowerFeedback(const MaxwellRegs& regs);
/// The query the last write to report_semaphore.query asks for, if any
std::optional<QueryCommand> LowerQuery(const MaxwellRegs& regs);
QueryType LowerCounterReset(const MaxwellRegs& regs);

/// The arguments of a draw without indices
DrawArgs LowerArrayDraw(MaxwellRegs::PrimitiveTopology topology, std::uint32_t first,
                        std::uint32_t count, std::uint32_t base_instance,
                        std::uint32_t instance_count);
/// The arguments of an indexed draw. The range of the index buffer is not used, first and count
/// replace it.
DrawArgs LowerIndexedDraw(MaxwellRegs::PrimitiveTopology topology,
                          const MaxwellRegs::IndexBuffer& buffer, std::uint32_t first,
                          std::uint32_t count, std::uint32_t base_vertex,
                          std::uint32_t base_instance, std::uint32_t instance_count);
/// The topology that replaces the one of the draws, if any
std::optional<MaxwellRegs::PrimitiveTopology> TopologyOverride(const MaxwellRegs& regs);

void Lower(const MaxwellRegs& regs, TargetsBlock& block);
void Lower(const MaxwellRegs& regs, ViewportsBlock& block);
void Lower(const MaxwellRegs& regs, VertexBuffersBlock& block);
void Lower(const LoweringSource& source, ProgramsBlock& block);
void Lower(const MaxwellRegs& regs, RasterBlock& block);
void Lower(const MaxwellRegs& regs, DepthStencilBlock& block);
void Lower(const MaxwellRegs& regs, BlendBlock& block);
void Lower(const MaxwellRegs& regs, VertexInputBlock& block);
void Lower(const MaxwellRegs& regs, ResourceTablesBlock& block);
void Lower(const MaxwellRegs& regs, TransformFeedbackBlock& block);

/// For the blocks made of 32 parts, one per vertex buffer or attribute: lowers the parts of the
/// mask again and leaves the others as they are. Returns the parts that changed and adds what
/// did to `changes`.
std::uint32_t LowerParts(const MaxwellRegs& regs, std::uint32_t parts,
                         VertexBuffersBlock& block, StateChanges& changes);
std::uint32_t LowerParts(const MaxwellRegs& regs, std::uint32_t parts,
                         VertexInputBlock& block, StateChanges& changes);

/// The blocks that read a register, see RegisterUse
std::array<RegisterUse, MaxwellRegs::NUM_REGS> LoweredRegisterUses();

} // namespace VideoCommon::IR
