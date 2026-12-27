// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What changed between two states of the GPU IR, in groups a backend sets together. The frontend
// compares each new block with the one it replaces; a backend adds the groups to what its command
// buffer lacks.

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon::IR {

/// In BlockKind order
enum class StateGroup : std::uint8_t {
    // Targets. A new sample count changes all the targets.
    Color0, ///< one per color target
    Color7 = Color0 + TargetsBlock::MaxColors - 1,
    Depth,
    RenderArea,
    OutputSlots,
    OutputFormats, ///< what pipelines are made for, depth format included
    // Viewports
    ViewportRects,
    Scissors,
    ViewportSwizzles,
    // Vertex buffers: StateChanges::vertex_buffers tells which ones
    VertexBuffers,
    VertexStrides,
    // Programs
    Programs,
    // Raster
    LineWidth,
    DepthBias,
    DepthBiasEnable,
    CullMode,
    FrontFace,
    DepthClamp,
    Discard,
    PrimitiveRestart,
    RestartIndex,
    SampleCounter,
    CoverageModulation,
    RasterPipeline, ///< the rest of the block, part of the pipeline everywhere
    // Depth stencil
    StencilValues, ///< references and masks
    StencilOps,
    StencilTest,
    DepthBounds,
    DepthBoundsTest,
    DepthCompare,
    DepthTest,
    DepthWrite,
    EarlyTests,
    // Blend
    ColorMasks,
    BlendEnables,
    BlendEquations,
    BlendConstants,
    AlphaTest,
    LogicOp,
    LogicOpEnable,
    // Vertex input
    VertexInput,
    VertexNumbers, ///< the NumberKind of an attribute, also in VertexInput
    // Resource tables
    ResourceTables,
    // Transform feedback
    CaptureBuffers,
    CaptureLayout, ///< what pipelines are made for
    // Not in a block: the index range of the draw
    IndexBuffer,
    Count,
};
constexpr std::size_t NumStateGroups = static_cast<std::size_t>(StateGroup::Count);

using GroupMask = std::uint64_t;
static_assert(NumStateGroups <= 64);

constexpr GroupMask GroupBit(StateGroup group) {
    return GroupMask{1} << static_cast<unsigned>(group);
}

constexpr GroupMask GroupRange(StateGroup first, StateGroup last) {
    return (GroupBit(last) << 1) - GroupBit(first);
}

/// Groups of the blocks of a kind
constexpr GroupMask GroupsOf(BlockKind kind) {
    switch (kind) {
    case BlockKind::Targets:
        return GroupRange(StateGroup::Color0, StateGroup::OutputFormats);
    case BlockKind::Viewports:
        return GroupRange(StateGroup::ViewportRects, StateGroup::ViewportSwizzles);
    case BlockKind::VertexBuffers:
        return GroupRange(StateGroup::VertexBuffers, StateGroup::VertexStrides);
    case BlockKind::Programs:
        return GroupBit(StateGroup::Programs);
    case BlockKind::Raster:
        return GroupRange(StateGroup::LineWidth, StateGroup::RasterPipeline);
    case BlockKind::DepthStencil:
        return GroupRange(StateGroup::StencilValues, StateGroup::EarlyTests);
    case BlockKind::Blend:
        return GroupRange(StateGroup::ColorMasks, StateGroup::LogicOpEnable);
    case BlockKind::VertexInput:
        return GroupRange(StateGroup::VertexInput, StateGroup::VertexNumbers);
    case BlockKind::ResourceTables:
        return GroupBit(StateGroup::ResourceTables);
    case BlockKind::TransformFeedback:
        return GroupRange(StateGroup::CaptureBuffers, StateGroup::CaptureLayout);
    case BlockKind::Count:
        break;
    }
    return 0;
}

struct StateChanges {
    GroupMask groups;
    std::uint32_t vertex_buffers; ///< bit i: vertex buffer i changed
    std::uint32_t pad;

    void Add(StateGroup group) {
        groups |= GroupBit(group);
    }
    void AddIf(bool changed, StateGroup group) {
        groups |= GroupMask{changed ? 1U : 0U} << static_cast<unsigned>(group);
    }
    void Add(const StateChanges& other) {
        groups |= other.groups;
        vertex_buffers |= other.vertex_buffers;
    }
    void AddBuffer(std::size_t index, const VertexBuffersBlock::Buffer& from,
                   const VertexBuffersBlock::Buffer& to) {
        const bool stride = from.stride != to.stride;
        const bool buffer = stride || from.address != to.address || from.size != to.size;
        vertex_buffers |= (buffer ? 1U : 0U) << index;
        AddIf(buffer, StateGroup::VertexBuffers);
        // Pipelines can also depend on which buffers are there
        AddIf(stride || (from.address != 0) != (to.address != 0), StateGroup::VertexStrides);
    }
    /// The part about the blocks of a kind
    StateChanges Only(BlockKind kind) const {
        return {groups & GroupsOf(kind),
                kind == BlockKind::VertexBuffers ? vertex_buffers : 0U, 0};
    }
    bool Covers(const StateChanges& other) const {
        return (other.groups & ~groups) == 0 && (other.vertex_buffers & ~vertex_buffers) == 0;
    }
};
static_assert(IsBlock<StateChanges> && sizeof(StateChanges) == 16);

/// All the groups of a kind, when there is no block to compare with
constexpr StateChanges AllChanges(BlockKind kind) {
    return {GroupsOf(kind), kind == BlockKind::VertexBuffers ? ~0U : 0U, 0};
}

/// What differs between two blocks of a kind. Every field is in a group.
StateChanges ChangesBetween(const TargetsBlock& from, const TargetsBlock& to);
StateChanges ChangesBetween(const ViewportsBlock& from, const ViewportsBlock& to);
StateChanges ChangesBetween(const VertexBuffersBlock& from, const VertexBuffersBlock& to);
StateChanges ChangesBetween(const ProgramsBlock& from, const ProgramsBlock& to);
StateChanges ChangesBetween(const RasterBlock& from, const RasterBlock& to);
StateChanges ChangesBetween(const DepthStencilBlock& from, const DepthStencilBlock& to);
StateChanges ChangesBetween(const BlendBlock& from, const BlendBlock& to);
StateChanges ChangesBetween(const VertexInputBlock& from, const VertexInputBlock& to);
StateChanges ChangesBetween(const ResourceTablesBlock& from, const ResourceTablesBlock& to);
StateChanges ChangesBetween(const TransformFeedbackBlock& from, const TransformFeedbackBlock& to);

} // namespace VideoCommon::IR
