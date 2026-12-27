// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <limits>

#include <cstdint>
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace Tegra {
namespace Control {
struct ChannelState;
}
} // namespace Tegra

namespace Vulkan {

namespace Dirty {

enum : uint8_t {
    First = VideoCommon::Dirty::LastCommonEntry,

    VertexInput,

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
    PrimitiveRestartEnable,
    RasterizerDiscardEnable,
    DepthBiasEnable,
    StateEnable,
    LogicOp,
    LogicOpEnable,
    DepthClampEnable,
    CoverageModulation,

    Blending,
    BlendEnable,
    BlendEquations,
    ColorMask,
    ViewportSwizzles,

    Last,
};
static_assert(Last <= std::numeric_limits<uint8_t>::max());

} // namespace Dirty

struct DynamicFeatures;

class StateTracker {
    using Maxwell = Tegra::Engines::Maxwell3D::Regs;

public:
    explicit StateTracker();

    void InvalidateCommandBufferState() {
        (*flags) |= invalidation_flags;
        current_topology = INVALID_TOPOLOGY;
        stencil_reset = true;
        last_depth_bias_enable = UNKNOWN_BOOL;
    }

    /// Makes the next draw record all the core dynamic state again. Buffers stay bound.
    void InvalidateDynamicState() {
        for (const int flag : {Dirty::Viewports, Dirty::Scissors, Dirty::DepthBias, Dirty::BlendConstants,
                               Dirty::DepthBounds, Dirty::StencilProperties, Dirty::StencilReference,
                               Dirty::StencilWriteMask, Dirty::StencilCompare, Dirty::LineWidth}) {
            (*flags)[flag] = true;
        }
        stencil_reset = true;
    }

    void InvalidateViewports() {
        (*flags)[Dirty::Viewports] = true;
    }

    void InvalidateScissors() {
        (*flags)[Dirty::Scissors] = true;
    }

    bool TouchViewports() {
        const bool dirty_viewports = Exchange(Dirty::Viewports, false);
        const bool rescale_viewports = Exchange(VideoCommon::Dirty::RescaleViewports, false);
        return dirty_viewports || rescale_viewports;
    }

    bool TouchScissors() {
        const bool dirty_scissors = Exchange(Dirty::Scissors, false);
        const bool rescale_scissors = Exchange(VideoCommon::Dirty::RescaleScissors, false);
        return dirty_scissors || rescale_scissors;
    }

    bool TouchDepthBias() {
        return Exchange(Dirty::DepthBias, false) ||
               Exchange(VideoCommon::Dirty::DepthBiasGlobal, false);
    }

    bool TouchBlendConstants() {
        return Exchange(Dirty::BlendConstants, false);
    }

    bool TouchDepthBounds() {
        return Exchange(Dirty::DepthBounds, false);
    }

    bool TouchStencilProperties() {
        return Exchange(Dirty::StencilProperties, false);
    }

    bool TouchStencilReference() {
        return Exchange(Dirty::StencilReference, false);
    }

    bool TouchStencilWriteMask() {
        return Exchange(Dirty::StencilWriteMask, false);
    }

    bool TouchStencilCompare() {
        return Exchange(Dirty::StencilCompare, false);
    }

    template <typename T>
    bool ExchangeCheck(T& old_value, T new_value) {
        bool result = old_value != new_value;
        old_value = new_value;
        return result;
    }

    bool CheckStencilReferenceFront(uint32_t new_value) {
        return ExchangeCheck(front.ref, new_value) || stencil_reset;
    }

    bool CheckStencilReferenceBack(uint32_t new_value) {
        return ExchangeCheck(back.ref, new_value) || stencil_reset;
    }

    bool CheckStencilWriteMaskFront(uint32_t new_value) {
        return ExchangeCheck(front.write_mask, new_value) || stencil_reset;
    }

    bool CheckStencilWriteMaskBack(uint32_t new_value) {
        return ExchangeCheck(back.write_mask, new_value) || stencil_reset;
    }

    bool CheckStencilCompareMaskFront(uint32_t new_value) {
        return ExchangeCheck(front.compare_mask, new_value) || stencil_reset;
    }

    bool CheckStencilCompareMaskBack(uint32_t new_value) {
        return ExchangeCheck(back.compare_mask, new_value) || stencil_reset;
    }

    void ClearStencilReset() {
        stencil_reset = false;
    }

    bool TouchLineWidth() const {
        return Exchange(Dirty::LineWidth, false);
    }

    bool TouchCullMode() {
        return Exchange(Dirty::CullMode, false);
    }

    bool TouchStateEnable() {
        return Exchange(Dirty::StateEnable, false);
    }

    bool TouchDepthBoundsTestEnable() {
        return Exchange(Dirty::DepthBoundsEnable, false);
    }

    bool TouchDepthTestEnable() {
        return Exchange(Dirty::DepthTestEnable, false);
    }

    bool TouchDepthWriteEnable() {
        return Exchange(Dirty::DepthWriteEnable, false);
    }

    bool TouchPrimitiveRestartEnable() {
        return Exchange(Dirty::PrimitiveRestartEnable, false);
    }

    bool TouchRasterizerDiscardEnable() {
        return Exchange(Dirty::RasterizerDiscardEnable, false);
    }

    bool TouchDepthBiasEnable() {
        return Exchange(Dirty::DepthBiasEnable, false);
    }

    bool TouchLogicOpEnable() {
        return Exchange(Dirty::LogicOpEnable, false);
    }

    bool TouchDepthClampEnable() {
        return Exchange(Dirty::DepthClampEnable, false);
    }

    bool TouchCoverageModulation() {
        return Exchange(Dirty::CoverageModulation, false);
    }

    bool TouchDepthCompareOp() {
        return Exchange(Dirty::DepthCompareOp, false);
    }

    bool TouchFrontFace() {
        return Exchange(Dirty::FrontFace, false);
    }

    bool TouchStencilOp() {
        return Exchange(Dirty::StencilOp, false);
    }

    bool TouchBlending() {
        return Exchange(Dirty::Blending, false);
    }

    bool TouchBlendEnable() {
        return Exchange(Dirty::BlendEnable, false);
    }

    bool TouchBlendEquations() {
        return Exchange(Dirty::BlendEquations, false);
    }

    bool TouchColorMask() {
        return Exchange(Dirty::ColorMask, false);
    }

    bool TouchStencilTestEnable() {
        return Exchange(Dirty::StencilTestEnable, false);
    }

    bool TouchLogicOp() {
        return Exchange(Dirty::LogicOp, false);
    }

    bool ChangePrimitiveTopology(Maxwell::PrimitiveTopology new_topology) {
        const bool has_changed = current_topology != new_topology;
        current_topology = new_topology;
        return has_changed;
    }

    bool CheckDepthBiasEnable(bool enable) {
        const uint8_t value = enable ? 1U : 0U;
        if (last_depth_bias_enable == value) {
            return false;
        }
        last_depth_bias_enable = value;
        return true;
    }

    void SetupTables(Tegra::Control::ChannelState& channel_state);

    /// Restricts dynamic and invalidation flags to the dynamic state this device actually handles
    void Configure(const DynamicFeatures& features);

    /// Groups that are in the pipeline key of some devices, and dynamic state on this one
    static VideoCommon::IR::GroupMask DynamicGroups(const DynamicFeatures& features);

    /// Adds the state that changed to what the command buffer lacks. Register writes mark nothing.
    static void AddChanges(Tegra::Engines::Maxwell3D& maxwell3d,
                           const VideoCommon::IR::StateChanges& changes,
                           VideoCommon::IR::GroupMask dynamic_groups);

    /// False when the command buffer already has all the dynamic state of the blocks, but for
    /// what depends on the topology
    bool HasDynamicChanges() const {
        return (*flags & dynamic_flags).any();
    }

    void ChangeChannel(Tegra::Control::ChannelState& channel_state);

    void InvalidateState();

private:
    static constexpr Maxwell::PrimitiveTopology INVALID_TOPOLOGY = static_cast<Maxwell::PrimitiveTopology>(~0u);
    static constexpr uint8_t UNKNOWN_BOOL = 2;

    bool Exchange(std::size_t id, bool new_value) const noexcept {
        const bool is_dirty = (*flags)[id];
        (*flags)[id] = new_value;
        return is_dirty;
    }

    struct StencilProperties {
        uint32_t ref = 0;
        uint32_t write_mask = 0;
        uint32_t compare_mask = 0;
    };

    Tegra::Engines::Maxwell3D::DirtyState::Flags* flags;
    Tegra::Engines::Maxwell3D::DirtyState::Flags default_flags;
    Tegra::Engines::Maxwell3D::DirtyState::Flags invalidation_flags;
    Tegra::Engines::Maxwell3D::DirtyState::Flags dynamic_flags;
    Maxwell::PrimitiveTopology current_topology = INVALID_TOPOLOGY;
    StencilProperties front{};
    StencilProperties back{};
    bool stencil_reset = false;
    uint8_t last_depth_bias_enable = UNKNOWN_BOOL;
};

} // namespace Vulkan
