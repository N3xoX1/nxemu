// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Turns Maxwell3D registers into GPU IR blocks: the only place that knows how Maxwell encodes
// the state the blocks hold. Blocks come in filled with zeroes.

#include <array>
#include <cstdint>

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"

namespace VideoCommon::IR {

using MaxwellRegs = Tegra::Engines::Maxwell3D::Regs;

/// The last program of each stage, so most blocks name their programs without the table's lock
struct ProgramNames {
    std::array<ProgramSource, ProgramsBlock::Count> sources{};
    std::array<ProgramHandle, ProgramsBlock::Count> handles{};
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

/// Per register, the KindMask of the blocks that read it
std::array<KindMask, MaxwellRegs::NUM_REGS> LoweredRegisterKinds();

} // namespace VideoCommon::IR
