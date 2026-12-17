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
#ifdef NXEMU_GPU_IR
#include "yuzu_video_core/ir/maxwell_frontend.h"
#endif
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"

#define OFF(field_name) MAXWELL3D_REG_INDEX(field_name)
#define NUM(field_name) (sizeof(Maxwell3D::Regs::field_name) / (sizeof(u32)))

namespace Vulkan {
namespace {
using namespace Dirty;
using namespace VideoCommon::Dirty;
using Tegra::Engines::Maxwell3D;
using Regs = Maxwell3D::Regs;
using Tables = Maxwell3D::DirtyState::Tables;
using Table = Maxwell3D::DirtyState::Table;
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
    for (int index = VertexAttribute0; index <= VertexAttribute31; ++index) {
        flags[index] = true;
    }
    for (int index = VertexBinding0; index <= VertexBinding31; ++index) {
        flags[index] = true;
    }
    return flags;
}

void SetupDirtyViewports(Tables& tables) {
    FillBlock(tables[0], OFF(viewport_transform), NUM(viewport_transform), Viewports);
    FillBlock(tables[0], OFF(viewports), NUM(viewports), Viewports);
    FillBlock(tables[1], OFF(surface_clip), NUM(surface_clip), Viewports);
    tables[0][OFF(viewport_scale_offset_enabled)] = Viewports;
    tables[1][OFF(window_origin)] = Viewports;
}

void SetupDirtyScissors(Tables& tables) {
    FillBlock(tables[0], OFF(scissor_test), NUM(scissor_test), Scissors);
}

void SetupDirtyDepthBias(Tables& tables) {
    Table& table = tables[0];
    table[OFF(depth_bias)] = DepthBias;
    table[OFF(depth_bias_clamp)] = DepthBias;
    table[OFF(slope_scale_depth_bias)] = DepthBias;
}

void SetupDirtyBlendConstants(Tables& tables) {
    FillBlock(tables[0], OFF(blend_color), NUM(blend_color), BlendConstants);
}

void SetupDirtyDepthBounds(Tables& tables) {
    FillBlock(tables[0], OFF(depth_bounds), NUM(depth_bounds), DepthBounds);
}

void SetupDirtyStencilProperties(Tables& tables) {
    const auto setup = [&](size_t position, u8 flag) {
        tables[0][position] = flag;
        tables[1][position] = StencilProperties;
    };
    tables[0][OFF(stencil_two_side_enable)] = StencilProperties;
    setup(OFF(stencil_front_ref), StencilReference);
    setup(OFF(stencil_front_mask), StencilWriteMask);
    setup(OFF(stencil_front_func_mask), StencilCompare);
    setup(OFF(stencil_back_ref), StencilReference);
    setup(OFF(stencil_back_mask), StencilWriteMask);
    setup(OFF(stencil_back_func_mask), StencilCompare);
}

void SetupDirtyLineWidth(Tables& tables) {
    tables[0][OFF(line_width_smooth)] = LineWidth;
    tables[0][OFF(line_width_aliased)] = LineWidth;
}

void SetupDirtyCullMode(Tables& tables) {
    Table& table = tables[0];
    table[OFF(gl_cull_face)] = CullMode;
    table[OFF(gl_cull_test_enabled)] = CullMode;
}

void SetupDirtyStateEnable(Tables& tables) {
    const auto setup = [&](size_t position, u8 flag) {
        tables[0][position] = flag;
        tables[1][position] = StateEnable;
    };
    setup(OFF(depth_bounds_enable), DepthBoundsEnable);
    setup(OFF(depth_test_enable), DepthTestEnable);
    setup(OFF(depth_write_enabled), DepthWriteEnable);
    setup(OFF(stencil_enable), StencilTestEnable);
    setup(OFF(primitive_restart.enabled), PrimitiveRestartEnable);
    setup(OFF(rasterize_enable), RasterizerDiscardEnable);
    setup(OFF(polygon_offset_point_enable), DepthBiasEnable);
    setup(OFF(polygon_offset_line_enable), DepthBiasEnable);
    setup(OFF(polygon_offset_fill_enable), DepthBiasEnable);
    setup(OFF(logic_op.enable), LogicOpEnable);
    setup(OFF(viewport_clip_control.geometry_clip), DepthClampEnable);
}

void SetupDirtyDepthCompareOp(Tables& tables) {
    tables[0][OFF(depth_test_func)] = DepthCompareOp;
}

void SetupDirtyFrontFace(Tables& tables) {
    Table& table = tables[0];
    table[OFF(gl_front_face)] = FrontFace;
    table[OFF(window_origin)] = FrontFace;
}

void SetupDirtyStencilOp(Tables& tables) {
    Table& table = tables[0];
    table[OFF(stencil_front_op.fail)] = StencilOp;
    table[OFF(stencil_front_op.zfail)] = StencilOp;
    table[OFF(stencil_front_op.zpass)] = StencilOp;
    table[OFF(stencil_front_op.func)] = StencilOp;
    table[OFF(stencil_back_op.fail)] = StencilOp;
    table[OFF(stencil_back_op.zfail)] = StencilOp;
    table[OFF(stencil_back_op.zpass)] = StencilOp;
    table[OFF(stencil_back_op.func)] = StencilOp;

    // Table 0 is used by StencilProperties
    tables[1][OFF(stencil_two_side_enable)] = StencilOp;
}

void SetupDirtyBlending(Tables& tables) {
    tables[0][OFF(color_mask_common)] = Blending;
    tables[1][OFF(color_mask_common)] = ColorMask;
    tables[0][OFF(blend_per_target_enabled)] = Blending;
    tables[1][OFF(blend_per_target_enabled)] = BlendEquations;
    FillBlock(tables[0], OFF(color_mask), NUM(color_mask), Blending);
    FillBlock(tables[1], OFF(color_mask), NUM(color_mask), ColorMask);
    FillBlock(tables[0], OFF(blend), NUM(blend), Blending);
    FillBlock(tables[1], OFF(blend), NUM(blend), BlendEquations);
    FillBlock(tables[1], OFF(blend.enable), NUM(blend.enable), BlendEnable);
    FillBlock(tables[0], OFF(blend_per_target), NUM(blend_per_target), Blending);
    FillBlock(tables[1], OFF(blend_per_target), NUM(blend_per_target), BlendEquations);
}

void SetupDirtySpecialOps(Tables& tables) {
    tables[0][OFF(logic_op.op)] = LogicOp;
}

void SetupDirtyViewportSwizzles(Tables& tables) {
    static constexpr size_t swizzle_offset = 6;
    for (size_t index = 0; index < Regs::NumViewports; ++index) {
        tables[1][OFF(viewport_transform) + index * NUM(viewport_transform[0]) + swizzle_offset] =
            ViewportSwizzles;
    }
}

void SetupDirtyVertexAttributes(Tables& tables) {
    for (size_t i = 0; i < Regs::NumVertexAttributes; ++i) {
        const size_t offset = OFF(vertex_attrib_format) + i * NUM(vertex_attrib_format[0]);
        FillBlock(tables[0], offset, NUM(vertex_attrib_format[0]), VertexAttribute0 + i);
    }
    FillBlock(tables[1], OFF(vertex_attrib_format), Regs::NumVertexAttributes, VertexInput);
}

void SetupDirtyVertexBindings(Tables& tables) {
    // Do NOT include stride here, it's implicit in VertexBuffer
    static constexpr size_t divisor_offset = 3;
    for (size_t i = 0; i < Regs::NumVertexArrays; ++i) {
        const u8 flag = static_cast<u8>(VertexBinding0 + i);
        tables[0][OFF(vertex_stream_instances) + i] = VertexInput;
        tables[1][OFF(vertex_stream_instances) + i] = flag;
        tables[0][OFF(vertex_streams) + i * NUM(vertex_streams[0]) + divisor_offset] = VertexInput;
        tables[1][OFF(vertex_streams) + i * NUM(vertex_streams[0]) + divisor_offset] = flag;
    }
}

#ifdef NXEMU_GPU_IR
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
    IR::GroupBit(IR::StateGroup::BlendConstants) | IR::GroupBit(IR::StateGroup::IndexBuffer);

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
#endif
} // Anonymous namespace

#ifdef NXEMU_GPU_IR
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
#endif

void StateTracker::SetupTables(Tegra::Control::ChannelState& channel_state) {
#ifdef NXEMU_GPU_IR
    if (IR::UseBlocks()) {
        // The changes of the blocks tell what the registers they are made from would
        const IR::RegisterUse* const uses = IR::RegisterUses();
        Table& key_registers = channel_state.maxwell_3d->dirty.pipeline_key_registers;
        Table& generation_kinds = channel_state.maxwell_3d->dirty.generation_kinds;
        for (size_t method = 0; method < Regs::NUM_REGS; ++method) {
            if ((uses[method] & IR::AllKinds) != 0) {
                key_registers[method] = 0;
                generation_kinds[method] = Maxwell3D::GEN_NONE;
            }
        }
        channel_state.maxwell_3d->dirty.blocks_tell_changes = true;
        channel_state.maxwell_3d->dirty.UpdateRegisterEffects();
        return;
    }
#endif
    Tegra::Engines::Maxwell3D::DirtyState::Tables& tables{channel_state.maxwell_3d->dirty.tables};
    SetupDirtyFlags(tables);
    SetupDirtyViewports(tables);
    SetupDirtyScissors(tables);
    SetupDirtyDepthBias(tables);
    SetupDirtyBlendConstants(tables);
    SetupDirtyDepthBounds(tables);
    SetupDirtyStencilProperties(tables);
    SetupDirtyLineWidth(tables);
    SetupDirtyCullMode(tables);
    SetupDirtyStateEnable(tables);
    SetupDirtyDepthCompareOp(tables);
    SetupDirtyFrontFace(tables);
    SetupDirtyStencilOp(tables);
    SetupDirtyBlending(tables);
    SetupDirtyViewportSwizzles(tables);
    SetupDirtyVertexAttributes(tables);
    SetupDirtyVertexBindings(tables);
    SetupDirtySpecialOps(tables);
    channel_state.maxwell_3d->dirty.UpdateRegisterEffects();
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
#ifdef NXEMU_GPU_IR
    dynamic_flags = MakeDynamicFlags();
#endif
}

} // namespace Vulkan
