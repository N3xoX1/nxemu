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

    /// All the blocks but the programs one only need the registers
    operator const MaxwellRegs&() const {
        return regs;
    }
};

ClearCommand LowerClear(const MaxwellRegs& regs, std::uint32_t layers);

/// Where the program of a graphics stage is
ProgramSource StageProgram(const MaxwellRegs& regs, std::size_t index, bool is_switch2);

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

/// The blocks that read a register, see RegisterUse. The Ampere class keeps vertex stream sizes
/// in the registers of Maxwell's inline upload.
std::array<RegisterUse, MaxwellRegs::NUM_REGS> LoweredRegisterUses(bool is_ampere = false);

} // namespace VideoCommon::IR
