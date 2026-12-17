// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// NXEMU_GPU_IR=verify: what the draws take from the blocks is compared with what the registers
// give, and the differences are counted. The unit tests make the same comparison without a game.

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/renderer_metal/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"

namespace Metal {

class Device;

/// State of a draw, from the Maxwell registers alone
namespace FromRegisters {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

[[nodiscard]] FixedPipelineState PipelineState(const Device& device, const Maxwell& regs,
                                               Maxwell::PrimitiveTopology topology,
                                               bool has_geometry_stage,
                                               const PipelineAttachments& attachments);
[[nodiscard]] Metal::RasterState RasterState(const Maxwell& regs);
[[nodiscard]] Metal::DynamicState DynamicState(const Maxwell& regs, IR::Topology topology);
[[nodiscard]] Metal::DepthStencilState DepthStencilState(const Maxwell& regs, bool has_depth,
                                                         bool has_stencil);
[[nodiscard]] f32 D24CompareOffset(const Maxwell& regs);
/// All the viewports, with a count of ViewportList::MAX
[[nodiscard]] ViewportList Viewports(const Maxwell& regs, const ViewportTarget& target);

} // namespace FromRegisters

/// What the encoder gets for a draw besides its pipeline
struct HostDrawState {
    const RasterState& raster;
    const DynamicState& dynamic;
    const DepthStencilState& depth_stencil;
    const ViewportList& viewports;
};

/// What it depends on besides the registers
struct HostDrawInputs {
    IR::Topology topology; ///< what the rasterizer gets
    ViewportTarget viewport_target;
    bool has_depth;
    bool has_stencil;
    bool needs_d24_offset;
    bool only_vertex_writes; ///< nothing is rasterized
};

/// The kinds of blocks whose part of the state differs
[[nodiscard]] IR::KindMask ComparePipelineStates(const FixedPipelineState& state,
                                                 const FixedPipelineState& registers);
[[nodiscard]] IR::KindMask CompareDrawState(const Tegra::Engines::Maxwell3D::Regs& regs,
                                            const HostDrawState& state,
                                            const HostDrawInputs& inputs);

/// Same, and reports them
void VerifyPipelineState(const FixedPipelineState& state, const FixedPipelineState& registers);
void VerifyDrawState(const Tegra::Engines::Maxwell3D::Regs& regs, const HostDrawState& state,
                     const HostDrawInputs& inputs);

} // namespace Metal
