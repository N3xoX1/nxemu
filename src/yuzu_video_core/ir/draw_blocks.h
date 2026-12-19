// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What a backend receives for each draw, whatever frontend made it.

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
    ClearCommand clear{}; ///< current only during Clear
};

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
