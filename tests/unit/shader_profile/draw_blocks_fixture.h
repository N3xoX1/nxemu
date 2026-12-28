// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/state_changes.h"

/// The blocks a draw gets from registers, and what changed in them since the last draw
class DrawBlocksFixture {
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    using Hint = Tegra::Engines::Maxwell3D::EngineHint;

public:
    DrawBlocksFixture() {
        blocks.targets = &targets;
        blocks.viewports = &viewports;
        blocks.vertex_buffers = &vertex_buffers;
        blocks.programs = &programs;
        blocks.raster = &raster;
        blocks.depth_stencil = &depth_stencil;
        blocks.blend = &blend;
        blocks.vertex_input = &vertex_input;
        blocks.resource_tables = &resource_tables;
        blocks.transform_feedback = &transform_feedback;
        blocks.program_table = &program_table;
    }
    DrawBlocksFixture(const DrawBlocksFixture&) = delete;
    DrawBlocksFixture& operator=(const DrawBlocksFixture&) = delete;

    const VideoCommon::IR::DrawBlocks& Draw(const Regs& regs, Regs::PrimitiveTopology topology,
                                            Hint hint) {
        Update(regs, targets);
        Update(regs, viewports);
        Update(regs, vertex_buffers);
        Update(regs, raster);
        Update(regs, depth_stencil);
        Update(regs, blend);
        Update(regs, vertex_input);
        Update(regs, transform_feedback);
        blocks.command.args.topology = static_cast<VideoCommon::IR::Topology>(topology);
        blocks.command.args.host_draw_parameters = hint == Hint::OnHLEMacro ? 1 : 0;
        return blocks;
    }

    /// Of the pipeline key, as DirtyState::recipe_changes. The reader clears them.
    VideoCommon::IR::GroupMask changes{~VideoCommon::IR::GroupMask{}};

private:
    template <class Block>
    void Update(const Regs& regs, Block& block) {
        Block next{};
        VideoCommon::IR::Lower(regs, next);
        changes |= VideoCommon::IR::ChangesBetween(block, next).groups &
                   ~VideoCommon::Dirty::NotInPipelineKey;
        block = next;
    }

    VideoCommon::IR::TargetsBlock targets{};
    VideoCommon::IR::ViewportsBlock viewports{};
    VideoCommon::IR::VertexBuffersBlock vertex_buffers{};
    VideoCommon::IR::ProgramsBlock programs{};
    VideoCommon::IR::RasterBlock raster{};
    VideoCommon::IR::DepthStencilBlock depth_stencil{};
    VideoCommon::IR::BlendBlock blend{};
    VideoCommon::IR::VertexInputBlock vertex_input{};
    VideoCommon::IR::ResourceTablesBlock resource_tables{};
    VideoCommon::IR::TransformFeedbackBlock transform_feedback{};
    VideoCommon::IR::ProgramTable program_table;
    VideoCommon::IR::DrawBlocks blocks{};
};
