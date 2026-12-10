// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Maxwell frontend of the GPU IR, step 2: it turns direct draws into IR draw commands built from
// the execute-side registers. The legacy rasterizer still draws; the IR is built beside it so
// its cost and its blocks can be measured and checked.
//
// NXEMU_GPU_IR=1 builds the IR, NXEMU_GPU_IR=verify also rebuilds every block on every draw and
// counts blocks the generation counters failed to report. Unset, nothing is built.

#include <array>
#include <cstdint>
#include <vector>

#include "yuzu_video_core/ir/ir_types.h"

namespace Tegra::Engines {
class Maxwell3D;
}

namespace VideoCommon::IR {

enum class Mode : std::uint8_t {
    Off,
    Build,
    Verify,
};

/// Read once from NXEMU_GPU_IR
Mode GetMode();

/// Called once per presented frame on the GPU thread: reports and clears the frame's stream
void OnFrame();

class MaxwellFrontend {
public:
    explicit MaxwellFrontend(Tegra::Engines::Maxwell3D& maxwell3d);

    /// A direct draw is about to run with the current registers
    void OnDirectDraw(bool indexed, std::uint32_t instance_count);

    /// A draw the IR does not describe yet: it runs on the legacy path only
    void OnLegacyDraw();

private:
    template <typename Block>
    struct Slot {
        Block block{};
        BlockId id = 0;
    };

    template <BlockKind kind, typename Block, typename Build>
    BlockId Update(Slot<Block>& slot, bool unchanged, Build&& build);

    void BuildTargets(TargetsBlock& block) const;
    void BuildViewports(ViewportsBlock& block) const;
    void BuildVertexBuffers(VertexBuffersBlock& block) const;
    void BuildPrograms(ProgramsBlock& block) const;
    void BuildUniforms(UniformsBlock& block) const;
    DrawArgs BuildArgs(bool indexed, std::uint32_t instance_count) const;

    Tegra::Engines::Maxwell3D& maxwell3d;
    Slot<TargetsBlock> targets;
    Slot<ViewportsBlock> viewports;
    Slot<VertexBuffersBlock> vertex_buffers;
    Slot<ProgramsBlock> programs;
    Slot<UniformsBlock> uniforms;
    std::uint64_t state_generation = ~std::uint64_t{0};
    std::uint64_t buffer_generation = ~std::uint64_t{0};
};

} // namespace VideoCommon::IR
