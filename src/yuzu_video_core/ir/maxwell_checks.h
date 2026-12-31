// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// NXEMU_GPU_IR=verify: what the blocks that the caches read mean, compared with the registers in
// another way than the one that made the blocks

#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"

namespace VideoCommon::IR {

/// The kinds of the targets, vertex buffers and programs blocks that do not say what the registers
/// do
[[nodiscard]] KindMask CompareWithRegisters(const Tegra::Engines::Maxwell3D::Regs& regs,
                                            const BlockTypes& blocks,
                                            const ProgramTable& program_table);

} // namespace VideoCommon::IR
