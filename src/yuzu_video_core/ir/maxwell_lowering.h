// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Turns Maxwell3D registers into GPU IR blocks: the only place that knows how Maxwell encodes
// the state the blocks hold. Blocks come in filled with zeroes.

#include <array>
#include <cstdint>

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"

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
};

void Lower(const LoweringSource& source, TargetsBlock& block);
void Lower(const LoweringSource& source, ViewportsBlock& block);
void Lower(const LoweringSource& source, VertexBuffersBlock& block);
void Lower(const LoweringSource& source, ProgramsBlock& block);
void Lower(const LoweringSource& source, RasterBlock& block);
void Lower(const LoweringSource& source, DepthStencilBlock& block);
void Lower(const LoweringSource& source, BlendBlock& block);
void Lower(const LoweringSource& source, VertexInputBlock& block);
void Lower(const LoweringSource& source, ResourceTablesBlock& block);
void Lower(const LoweringSource& source, TransformFeedbackBlock& block);

/// For the blocks made of 32 parts, one per vertex buffer or attribute: lowers the parts of the
/// mask again and leaves the others as they are. Returns the parts that changed and adds what
/// did to `changes`.
std::uint32_t LowerParts(const LoweringSource& source, std::uint32_t parts,
                         VertexBuffersBlock& block, StateChanges& changes);
std::uint32_t LowerParts(const LoweringSource& source, std::uint32_t parts,
                         VertexInputBlock& block, StateChanges& changes);

/// The blocks that read a register, see RegisterUse
std::array<RegisterUse, MaxwellRegs::NUM_REGS> LoweredRegisterUses();

} // namespace VideoCommon::IR
