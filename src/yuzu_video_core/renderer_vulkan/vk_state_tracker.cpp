// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>

#include <cstdint>
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"

namespace Vulkan {
namespace {
using namespace Dirty;
using namespace VideoCommon::Dirty;
using Tegra::Engines::Maxwell3D;
using Regs = Maxwell3D::Regs;
using Flags = Maxwell3D::DirtyState::Flags;

Flags MakeInvalidationFlags(const DynamicFeatures& features) {
    static constexpr int BASE_INVALIDATION_FLAGS[]{
        Viewports,
        Scissors,
        DepthBias,
        BlendConstants,
        DepthBounds,
        StencilProperties,
        StencilReference,
        StencilWriteMask,
        StencilCompare,
        LineWidth,
        VertexBuffers,
    };
    Flags flags{};
    for (const int flag : BASE_INVALIDATION_FLAGS) {
        flags[flag] = true;
    }
    for (int index = VertexBuffer0; index <= VertexBuffer31; ++index) {
        flags[index] = true;
    }
    if (features.has_extended_dynamic_state) {
        for (const int flag : std::initializer_list<int>{
                 CullMode, DepthBoundsEnable, DepthTestEnable, DepthWriteEnable, DepthCompareOp,
                 FrontFace, StencilOp, StencilTestEnable, StateEnable}) {
            flags[flag] = true;
        }
        if (features.has_extended_dynamic_state_2) {
            flags[PrimitiveRestartEnable] = true;
            flags[RasterizerDiscardEnable] = true;
            flags[DepthBiasEnable] = true;
        }
        if (features.has_extended_dynamic_state_2_extra) {
            flags[LogicOp] = true;
        }
        if (features.has_extended_dynamic_state_3_blend) {
            flags[Blending] = true;
            flags[ColorMask] = true;
            flags[BlendEquations] = true;
            flags[BlendEnable] = true;
        }
        if (features.has_extended_dynamic_state_3_enables) {
            flags[LogicOpEnable] = true;
            flags[DepthClampEnable] = true;
            flags[CoverageModulation] = true;
        }
    }
    if (features.has_dynamic_vertex_input) {
        flags[VertexInput] = true;
    }
    return flags;
}

namespace IR = VideoCommon::IR;

/// Flags each state group sets
GroupFlags MakeGroupFlags() {
    GroupFlags table = CommonGroupFlags();
    const auto set = [&table](IR::StateGroup group, std::initializer_list<int> flags) {
        SetGroupFlags(table, group, flags);
    };
    // Blending is off for an integer target
    set(IR::StateGroup::OutputFormats, {Blending, BlendEnable});
    set(IR::StateGroup::ViewportRects, {Viewports});
    set(IR::StateGroup::Scissors, {Scissors});
    // Hosts without viewport swizzles flip the viewport itself
    set(IR::StateGroup::ViewportSwizzles, {ViewportSwizzles, Viewports});
    set(IR::StateGroup::LineWidth, {LineWidth});
    set(IR::StateGroup::DepthBias, {DepthBias});
    set(IR::StateGroup::DepthBiasEnable, {DepthBiasEnable, StateEnable});
    set(IR::StateGroup::CullMode, {CullMode});
    set(IR::StateGroup::FrontFace, {FrontFace});
    set(IR::StateGroup::DepthClamp, {DepthClampEnable, StateEnable});
    set(IR::StateGroup::CoverageModulation, {CoverageModulation, StateEnable});
    set(IR::StateGroup::Discard, {RasterizerDiscardEnable, StateEnable});
    set(IR::StateGroup::PrimitiveRestart, {PrimitiveRestartEnable, StateEnable});
    set(IR::StateGroup::StencilValues,
        {StencilProperties, StencilReference, StencilWriteMask, StencilCompare});
    set(IR::StateGroup::StencilOps, {StencilOp});
    set(IR::StateGroup::StencilTest, {StencilTestEnable, StateEnable});
    set(IR::StateGroup::DepthBounds, {DepthBounds});
    set(IR::StateGroup::DepthBoundsTest, {DepthBoundsEnable, StateEnable});
    set(IR::StateGroup::DepthCompare, {DepthCompareOp});
    set(IR::StateGroup::DepthTest, {DepthTestEnable, StateEnable});
    set(IR::StateGroup::DepthWrite, {DepthWriteEnable, StateEnable});
    set(IR::StateGroup::ColorMasks, {Blending, ColorMask});
    set(IR::StateGroup::BlendEnables, {Blending, BlendEnable});
    set(IR::StateGroup::BlendEquations, {Blending, BlendEquations});
    set(IR::StateGroup::BlendConstants, {BlendConstants});
    set(IR::StateGroup::LogicOp, {LogicOp});
    set(IR::StateGroup::LogicOpEnable, {LogicOpEnable, StateEnable});
    set(IR::StateGroup::VertexInput, {VertexInput});
    return table;
}

const GroupFlags GROUP_FLAGS = MakeGroupFlags();

/// Flags the dynamic state is recorded for, see RasterizerVulkan::UpdateDynamicStates
Flags MakeDynamicFlags(const DynamicFeatures& features) {
    Flags flags{};
    for (const int flag : std::initializer_list<int>{
             Viewports, RescaleViewports, Scissors, RescaleScissors, DepthBias, DepthBiasGlobal,
             BlendConstants, DepthBounds, StencilProperties, LineWidth}) {
        flags[flag] = true;
    }
    if (features.has_extended_dynamic_state) {
        for (const int flag : std::initializer_list<int>{CullMode, DepthCompareOp, FrontFace,
                                                         StencilOp, StateEnable}) {
            flags[flag] = true;
        }
        if (features.has_extended_dynamic_state_2) {
            flags[DepthBiasEnable] = true;
        }
        if (features.has_extended_dynamic_state_2_extra) {
            flags[LogicOp] = true;
        }
        if (features.has_extended_dynamic_state_3_blend) {
            flags[Blending] = true;
        }
    }
    if (features.has_dynamic_vertex_input) {
        flags[VertexInput] = true;
    }
    return flags;
}
} // Anonymous namespace

void StateTracker::Configure(const DynamicFeatures& features) {
    invalidation_flags = MakeInvalidationFlags(features);
    dynamic_flags = MakeDynamicFlags(features);
}

IR::GroupMask StateTracker::DynamicGroups(const DynamicFeatures& features) {
    // As in FixedPipelineState::RefreshFromBlocks. The blend equation also tells if the shader
    // has a second color output, so it stays in the key.
    IR::GroupMask groups = 0;
    if (features.has_extended_dynamic_state) {
        groups |= IR::GroupBit(IR::StateGroup::CullMode) | IR::GroupBit(IR::StateGroup::FrontFace) |
                  IR::GroupRange(IR::StateGroup::StencilOps, IR::StateGroup::StencilTest) |
                  IR::GroupRange(IR::StateGroup::DepthBoundsTest, IR::StateGroup::DepthWrite);
        if (features.has_dynamic_vertex_input || !features.has_vertex_stride_workaround) {
            groups |= IR::GroupBit(IR::StateGroup::VertexStrides);
        }
    }
    if (features.has_extended_dynamic_state_2 || features.has_extended_dynamic_state_2_extra) {
        groups |= IR::GroupBit(IR::StateGroup::DepthBiasEnable) |
                  IR::GroupBit(IR::StateGroup::Discard) |
                  IR::GroupBit(IR::StateGroup::PrimitiveRestart);
    }
    if (features.has_extended_dynamic_state_2_extra) {
        groups |= IR::GroupBit(IR::StateGroup::LogicOp);
    }
    if (features.has_extended_dynamic_state_3_blend) {
        groups |= IR::GroupBit(IR::StateGroup::ColorMasks);
    }
    if (features.has_extended_dynamic_state_3_enables) {
        groups |= IR::GroupBit(IR::StateGroup::LogicOpEnable) |
                  IR::GroupBit(IR::StateGroup::DepthClamp) |
                  IR::GroupBit(IR::StateGroup::CoverageModulation);
    }
    if (features.has_dynamic_vertex_input) {
        groups |= IR::GroupBit(IR::StateGroup::VertexInput);
    }
    return groups;
}

void StateTracker::AddChanges(Maxwell3D& maxwell3d, const IR::StateChanges& changes,
                              IR::GroupMask dynamic_groups) {
    VideoCommon::Dirty::AddChanges(maxwell3d, changes, GROUP_FLAGS, dynamic_groups);
}

void StateTracker::SetupTables(Tegra::Control::ChannelState& channel_state) {
    TakeChangesFromBlocks(channel_state.maxwell_3d->dirty);
}

void StateTracker::ChangeChannel(Tegra::Control::ChannelState& channel_state) {
    flags = &channel_state.maxwell_3d->dirty.flags;
}

void StateTracker::InvalidateState() {
    flags->set();
    current_topology = INVALID_TOPOLOGY;
    stencil_reset = true;
    last_depth_bias_enable = UNKNOWN_BOOL;
}

StateTracker::StateTracker()
    : flags{&default_flags}, default_flags{},
      invalidation_flags{MakeInvalidationFlags(DynamicFeatures{})},
      dynamic_flags{MakeDynamicFlags(DynamicFeatures{})} {}

} // namespace Vulkan
