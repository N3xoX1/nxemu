// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <initializer_list>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace VideoCommon::Dirty {

enum : u8 {
    NullEntry = 0,

    RenderTargets,
    RenderTargetControl,
    ColorBuffer0,
    ColorBuffer1,
    ColorBuffer2,
    ColorBuffer3,
    ColorBuffer4,
    ColorBuffer5,
    ColorBuffer6,
    ColorBuffer7,
    ZetaBuffer,
    RescaleViewports,
    RescaleScissors,

    VertexBuffers,
    VertexBuffer0,
    VertexBuffer31 = VertexBuffer0 + 31,

    IndexBuffer,

    Shaders,

    // Special entries
    DepthBiasGlobal,

    LastCommonEntry,
};

/// Flags each state group of the GPU IR sets
using GroupFlags =
    std::array<Tegra::Engines::Maxwell3D::DirtyState::Flags, IR::NumStateGroups>;

void SetGroupFlags(GroupFlags& table, IR::StateGroup group, std::initializer_list<int> flags);

/// The common flags of every group. A backend adds its own.
GroupFlags CommonGroupFlags();

/// The registers the blocks are made from change nothing themselves. The register tables of the
/// backend must be set before.
void TakeChangesFromBlocks(Tegra::Engines::Maxwell3D::DirtyState& dirty);

/// Groups that no pipeline key reads, on any device
constexpr IR::GroupMask NotInPipelineKey =
    IR::GroupRange(IR::StateGroup::Color0, IR::StateGroup::OutputSlots) |
    IR::GroupRange(IR::StateGroup::ViewportRects, IR::StateGroup::Scissors) |
    IR::GroupBit(IR::StateGroup::VertexBuffers) | IR::GroupBit(IR::StateGroup::LineWidth) |
    IR::GroupBit(IR::StateGroup::DepthBias) | IR::GroupBit(IR::StateGroup::RestartIndex) |
    IR::GroupBit(IR::StateGroup::SampleCounter) | IR::GroupBit(IR::StateGroup::StencilValues) |
    IR::GroupBit(IR::StateGroup::DepthBounds) | IR::GroupBit(IR::StateGroup::BlendConstants) |
    IR::GroupBit(IR::StateGroup::CaptureBuffers) | IR::GroupBit(IR::StateGroup::IndexBuffer);

/// Groups that only reach the pipeline and the dynamic state, which every draw updates: a draw
/// can keep the bindings of the last one when they change
constexpr IR::GroupMask NotInBindings =
    IR::GroupBit(IR::StateGroup::Scissors) | IR::GroupBit(IR::StateGroup::LineWidth) |
    IR::GroupBit(IR::StateGroup::DepthBias) | IR::GroupBit(IR::StateGroup::RestartIndex) |
    IR::GroupBit(IR::StateGroup::SampleCounter) | IR::GroupBit(IR::StateGroup::StencilValues) |
    IR::GroupBit(IR::StateGroup::DepthBounds) | IR::GroupBit(IR::StateGroup::BlendConstants) |
    IR::GroupsOf(IR::BlockKind::VertexInput) | IR::GroupBit(IR::StateGroup::IndexBuffer);

/// Sets the flags and generations of what changed in the blocks.
/// @param dynamic_groups Groups of the pipeline key that are dynamic state on this device
inline void AddChanges(Tegra::Engines::Maxwell3D& maxwell3d, const IR::StateChanges& changes,
                       const GroupFlags& group_flags, IR::GroupMask dynamic_groups) {
    using Tegra::Engines::Maxwell3D;
    constexpr IR::GroupMask vertex_buffer_groups = IR::GroupsOf(IR::BlockKind::VertexBuffers);
    Maxwell3D::DirtyState& dirty = maxwell3d.dirty;
    if (changes.groups == IR::GroupBit(IR::StateGroup::IndexBuffer)) [[likely]] {
        dirty.flags[IndexBuffer] = true;
        return;
    }
    Maxwell3D::DirtyState::Flags added =
        Maxwell3D::DirtyState::Flags{changes.vertex_buffers} << VertexBuffer0;
    for (IR::GroupMask groups = changes.groups; groups != 0; groups &= groups - 1) {
        added |= group_flags[static_cast<std::size_t>(std::countr_zero(groups))];
    }
    dirty.flags |= added;
    if ((changes.groups & vertex_buffer_groups) != 0) {
        maxwell3d.AddGeneration(Maxwell3D::GEN_BUFFERS);
    }
    if ((changes.groups & ~(vertex_buffer_groups | NotInBindings)) != 0) {
        maxwell3d.AddGeneration(Maxwell3D::GEN_STATE);
    }
    const IR::GroupMask key_groups = changes.groups & ~NotInPipelineKey;
    dirty.pipeline_key_changed |= (key_groups & ~dynamic_groups) != 0;
    dirty.dynamic_state_changed |= (key_groups & dynamic_groups) != 0;
}

} // namespace VideoCommon::Dirty
