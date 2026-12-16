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

void LowerTargets(const MaxwellRegs& regs, TargetsBlock& block);
void LowerViewports(const MaxwellRegs& regs, ViewportsBlock& block);
void LowerVertexBuffers(const MaxwellRegs& regs, VertexBuffersBlock& block);
void LowerPrograms(const MaxwellRegs& regs, ProgramTable& table, ProgramNames& names,
                   ProgramsBlock& block);

/// Per register, the KindMask of the blocks that read it
std::array<std::uint8_t, MaxwellRegs::NUM_REGS> LoweredRegisterKinds();

} // namespace VideoCommon::IR
