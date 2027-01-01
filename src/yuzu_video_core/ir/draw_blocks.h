// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What a backend receives for each draw, whatever frontend made it.

#include <array>
#include <cstdint>

#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/program_table.h"

namespace VideoCommon::IR {

/// The state and the arguments of the draw the backend is about to record. The blocks are copies
/// of the GPU thread, which no other thread writes, and stay the same until the next draw.
/// An unchanged id in the command is an unchanged block. No pointer is null.
struct DrawBlocks {
    const TargetsBlock* targets;
    const ViewportsBlock* viewports;
    const VertexBuffersBlock* vertex_buffers;
    const ProgramsBlock* programs;
    const RasterBlock* raster;
    const DepthStencilBlock* depth_stencil;
    const BlendBlock* blend;
    const VertexInputBlock* vertex_input;
    const ResourceTablesBlock* resource_tables;
    const TransformFeedbackBlock* transform_feedback;
    const ProgramTable* program_table; ///< names the programs of the programs block
    DrawCommand command;
};

/// Draw state that a DrawTexture command follows, for color target 0
struct DrawTextureState {
    BlendBlock::Target blend{};
    std::array<float, 4> blend_constants{};
    CompareOp alpha_compare{CompareOp::Always};
    float alpha_reference{};
};

[[nodiscard]] inline DrawTextureState StateOfDrawTexture(const DrawBlocks& draw) {
    const BlendBlock& blend = *draw.blend;
    DrawTextureState state{};
    state.alpha_compare = blend.alpha_compare;
    state.alpha_reference = blend.alpha_reference;
    // Integer targets do not blend, and a backend copies with one color output
    if (blend.targets[0].enable != 0 && !UsesSecondSource(blend.targets[0]) &&
        !VideoCore::Surface::IsPixelFormatInteger(draw.targets->output_formats[0])) {
        state.blend = blend.targets[0];
        state.blend_constants = blend.constants;
    } else {
        state.blend.write_mask = blend.targets[0].write_mask;
    }
    return state;
}

/// To look for a bug, NXEMU_GPU_IR=verify rebuilds every block from the registers on every draw,
/// computes the backend state from the registers too, and counts the differences.
enum class Mode : std::uint8_t { On, Verify };

/// Read when the module loads
namespace Options {
extern const Mode MODE;
} // namespace Options

inline Mode GetMode() {
    return Options::MODE;
}

/// The backend computed state from a block that differs from the registers, for verify
void ReportBackendMismatch(BlockKind kind);

} // namespace VideoCommon::IR
