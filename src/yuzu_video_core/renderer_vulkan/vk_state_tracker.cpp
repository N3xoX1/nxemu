// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <initializer_list>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"

namespace Vulkan {
namespace {
using namespace Dirty;
using namespace VideoCommon::Dirty;
using Tegra::Engines::Maxwell3D;
using Regs = Maxwell3D::Regs;
using Flags = Maxwell3D::DirtyState::Flags;

Flags MakeInvalidationFlags() {
    static constexpr int INVALIDATION_FLAGS[]{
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
        CullMode,
        DepthBoundsEnable,
        DepthTestEnable,
        DepthWriteEnable,
        DepthCompareOp,
        FrontFace,
        StencilOp,
        StencilTestEnable,
        VertexBuffers,
        VertexInput,
        StateEnable,
        PrimitiveRestartEnable,
        RasterizerDiscardEnable,
        DepthBiasEnable,
        LogicOpEnable,
        DepthClampEnable,
        LogicOp,
        Blending,
        ColorMask,
        BlendEquations,
        BlendEnable,
    };
    Flags flags{};
    for (const int flag : INVALIDATION_FLAGS) {
        flags[flag] = true;
    }
    for (int index = VertexBuffer0; index <= VertexBuffer31; ++index) {
        flags[index] = true;
    }
    return flags;
}

namespace IR = VideoCommon::IR;

/// Flags each state group sets
std::array<Flags, IR::NumStateGroups> MakeGroupFlags() {
    std::array<Flags, IR::NumStateGroups> table{};
    const auto set = [&table](IR::StateGroup group, std::initializer_list<int> flags) {
        for (const int flag : flags) {
            table[static_cast<size_t>(group)][flag] = true;
        }
    };
    for (int i = 0; i < static_cast<int>(Regs::NumRenderTargets); ++i) {
        set(static_cast<IR::StateGroup>(static_cast<int>(IR::StateGroup::Color0) + i),
            {RenderTargets, ColorBuffer0 + i});
    }
    set(IR::StateGroup::Depth, {RenderTargets, ZetaBuffer});
    set(IR::StateGroup::RenderArea, {RenderTargets});
    set(IR::StateGroup::OutputSlots, {RenderTargets, RenderTargetControl});
    // Blending is off for an integer target
    set(IR::StateGroup::OutputFormats, {Blending, BlendEnable});
    set(IR::StateGroup::ViewportRects, {Viewports});
    set(IR::StateGroup::Scissors, {Scissors});
    // Hosts without viewport swizzles flip the viewport itself
    set(IR::StateGroup::ViewportSwizzles, {ViewportSwizzles, Viewports});
    set(IR::StateGroup::VertexBuffers, {VertexBuffers});
    set(IR::StateGroup::Programs, {Shaders});
    set(IR::StateGroup::LineWidth, {LineWidth});
    set(IR::StateGroup::DepthBias, {DepthBias});
    set(IR::StateGroup::DepthBiasEnable, {DepthBiasEnable, StateEnable});
    set(IR::StateGroup::CullMode, {CullMode});
    set(IR::StateGroup::FrontFace, {FrontFace});
    set(IR::StateGroup::DepthClamp, {DepthClampEnable, StateEnable});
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
    set(IR::StateGroup::IndexBuffer, {IndexBuffer});
    return table;
}

const std::array<Flags, IR::NumStateGroups> GROUP_FLAGS = MakeGroupFlags();

/// Groups that no pipeline key reads, on any device
constexpr IR::GroupMask NOT_IN_PIPELINE_KEY =
    IR::GroupRange(IR::StateGroup::Color0, IR::StateGroup::OutputSlots) |
    IR::GroupRange(IR::StateGroup::ViewportRects, IR::StateGroup::Scissors) |
    IR::GroupBit(IR::StateGroup::VertexBuffers) | IR::GroupBit(IR::StateGroup::LineWidth) |
    IR::GroupBit(IR::StateGroup::DepthBias) | IR::GroupBit(IR::StateGroup::SampleCounter) |
    IR::GroupBit(IR::StateGroup::StencilValues) | IR::GroupBit(IR::StateGroup::DepthBounds) |
    IR::GroupBit(IR::StateGroup::BlendConstants) | IR::GroupBit(IR::StateGroup::CaptureBuffers) |
    IR::GroupBit(IR::StateGroup::IndexBuffer);

constexpr IR::GroupMask VERTEX_BUFFER_GROUPS = IR::GroupsOf(IR::BlockKind::VertexBuffers);

/// Groups that only reach the pipeline and the dynamic state, which every draw updates: a draw
/// can keep the bindings of the last one when they change
constexpr IR::GroupMask NOT_IN_BINDINGS =
    IR::GroupBit(IR::StateGroup::Scissors) | IR::GroupBit(IR::StateGroup::LineWidth) |
    IR::GroupBit(IR::StateGroup::DepthBias) | IR::GroupBit(IR::StateGroup::SampleCounter) |
    IR::GroupBit(IR::StateGroup::StencilValues) | IR::GroupBit(IR::StateGroup::DepthBounds) |
    IR::GroupBit(IR::StateGroup::BlendConstants) | IR::GroupsOf(IR::BlockKind::VertexInput) |
    IR::GroupBit(IR::StateGroup::IndexBuffer);

/// Flags the dynamic state is recorded for, see RasterizerVulkan::UpdateDynamicStates
Flags MakeDynamicFlags() {
    Flags flags{};
    for (const int flag : std::initializer_list<int>{
             Viewports, RescaleViewports, Scissors, RescaleScissors, DepthBias, DepthBiasGlobal,
             BlendConstants, DepthBounds, StencilProperties, LineWidth, CullMode, DepthCompareOp,
             FrontFace, StencilOp, StateEnable, DepthBiasEnable, LogicOp, Blending, VertexInput}) {
        flags[flag] = true;
    }
    return flags;
}
} // Anonymous namespace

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
                  IR::GroupBit(IR::StateGroup::DepthClamp);
    }
    if (features.has_dynamic_vertex_input) {
        groups |= IR::GroupBit(IR::StateGroup::VertexInput);
    }
    return groups;
}

void StateTracker::AddChanges(Maxwell3D& maxwell3d, const IR::StateChanges& changes,
                              IR::GroupMask dynamic_groups) {
    Maxwell3D::DirtyState& dirty = maxwell3d.dirty;
    if (changes.groups == IR::GroupBit(IR::StateGroup::IndexBuffer)) [[likely]] {
        dirty.flags[IndexBuffer] = true;
        return;
    }
    Flags added = Flags{changes.vertex_buffers} << VertexBuffer0;
    for (IR::GroupMask groups = changes.groups; groups != 0; groups &= groups - 1) {
        added |= GROUP_FLAGS[static_cast<size_t>(std::countr_zero(groups))];
    }
    dirty.flags |= added;
    if ((changes.groups & VERTEX_BUFFER_GROUPS) != 0) {
        maxwell3d.AddGeneration(Maxwell3D::GEN_BUFFERS);
    }
    if ((changes.groups & ~(VERTEX_BUFFER_GROUPS | NOT_IN_BINDINGS)) != 0) {
        maxwell3d.AddGeneration(Maxwell3D::GEN_STATE);
    }
    const IR::GroupMask key_groups = changes.groups & ~NOT_IN_PIPELINE_KEY;
    dirty.pipeline_key_changed |= (key_groups & ~dynamic_groups) != 0;
    dirty.dynamic_state_changed |= (key_groups & dynamic_groups) != 0;
}

void StateTracker::SetupTables(Tegra::Control::ChannelState& channel_state) {
    // The changes of the blocks tell what the registers they are made from would
    Maxwell3D::DirtyState& dirty = channel_state.maxwell_3d->dirty;
    const IR::RegisterUse* const uses = IR::RegisterUses();
    for (size_t method = 0; method < Regs::NUM_REGS; ++method) {
        if ((uses[method] & IR::AllKinds) != 0) {
            dirty.pipeline_key_registers[method] = 0;
            dirty.generation_kinds[method] = Maxwell3D::GEN_NONE;
        }
    }
    dirty.blocks_tell_changes = true;
    dirty.UpdateRegisterEffects();
}

void StateTracker::ChangeChannel(Tegra::Control::ChannelState& channel_state) {
    flags = &channel_state.maxwell_3d->dirty.flags;
}

void StateTracker::InvalidateState() {
    flags->set();
    current_topology = INVALID_TOPOLOGY;
    stencil_reset = true;
}

StateTracker::StateTracker()
    : flags{&default_flags}, default_flags{}, invalidation_flags{MakeInvalidationFlags()} {
    dynamic_flags = MakeDynamicFlags();
}

} // namespace Vulkan
