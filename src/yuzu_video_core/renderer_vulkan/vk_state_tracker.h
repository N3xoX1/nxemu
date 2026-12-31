// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include <emmintrin.h>
#endif
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace VideoCommon {
struct DynamicFeatures;
}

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

using VideoCommon::DynamicFeatures;

class StateTracker {

public:
    explicit StateTracker();

    using Flags = VideoCommon::IR::DirtyState::Flags;

    // Top-level tests in UpdateDynamicStates after the viewport check.
    // Unsupported extensions may leave their flags set indefinitely.
    static Flags DynamicMask(bool extended, bool ext2, bool extras2, bool ext3, bool vertex) {
        Flags mask{};
        mask.set(Dirty::Scissors).set(VideoCommon::Dirty::RescaleScissors);
        mask.set(Dirty::DepthBias).set(VideoCommon::Dirty::DepthBiasGlobal);
        mask.set(Dirty::BlendConstants).set(Dirty::DepthBounds);
        mask.set(Dirty::StencilProperties).set(Dirty::LineWidth);
        if (extended) {
            mask.set(Dirty::CullMode).set(Dirty::DepthCompareOp).set(Dirty::FrontFace);
            mask.set(Dirty::StencilOp).set(Dirty::StateEnable);
            mask.set(Dirty::DepthBiasEnable, ext2);
            mask.set(Dirty::LogicOp, extras2);
            mask.set(Dirty::Blending, ext3);
        }
        mask.set(Dirty::VertexInput, vertex);
        return mask;
    }

    bool NeedsDynamicUpdate(const Flags& mask, bool track_topology,
                            VideoCommon::IR::Topology topology) const noexcept {
        return (track_topology && current_topology != topology) || FlagsOverlap(*flags, mask);
    }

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
        const bool local = Exchange(Dirty::DepthBias, false);
        const bool global = Exchange(VideoCommon::Dirty::DepthBiasGlobal, false);
        return local || global;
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

    bool ChangePrimitiveTopology(VideoCommon::IR::Topology new_topology) {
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


    /// Restricts dynamic and invalidation flags to the dynamic state this device actually handles
    void Configure(const DynamicFeatures& features);

    /// Groups that are in the pipeline key of some devices, and dynamic state on this one
    static VideoCommon::IR::GroupMask DynamicGroups(const DynamicFeatures& features);

    /// Adds the state that changed to what the command buffer lacks. Register writes mark nothing.
    static void AddChanges(VideoCommon::IR::DirtyState& dirty,
                           const VideoCommon::IR::StateChanges& changes,
                           VideoCommon::IR::GroupMask dynamic_groups);

    /// False when the command buffer already has all the dynamic state of the blocks, but for
    /// what depends on the topology
    bool HasDynamicChanges() const noexcept {
        return FlagsOverlap(*flags, dynamic_flags);
    }

    void ChangeChannel(VideoCommon::IR::GraphicsState& graphics);

    void InvalidateState();

private:
    static constexpr VideoCommon::IR::Topology INVALID_TOPOLOGY = static_cast<VideoCommon::IR::Topology>(~0u);
    static constexpr uint8_t UNKNOWN_BOOL = 2;

    static bool FlagsOverlap(const Flags& a, const Flags& b) noexcept {
        if constexpr (sizeof(Flags) == 16) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
            uint32x4_t va, vb;
            std::memcpy(&va, &a, 16);
            std::memcpy(&vb, &b, 16);
            return vmaxvq_u32(vandq_u32(va, vb)) != 0;
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
            const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&a));
            const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&b));
            const __m128i z = _mm_setzero_si128();
            return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(va, vb), z)) != 0xFFFF;
#endif
        } else if constexpr (sizeof(Flags) == 32) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
            uint32x4_t a0, a1, b0, b1;
            std::memcpy(&a0, reinterpret_cast<const uint8_t*>(&a), 16);
            std::memcpy(&a1, reinterpret_cast<const uint8_t*>(&a) + 16, 16);
            std::memcpy(&b0, reinterpret_cast<const uint8_t*>(&b), 16);
            std::memcpy(&b1, reinterpret_cast<const uint8_t*>(&b) + 16, 16);
            return vmaxvq_u32(vorrq_u32(vandq_u32(a0, b0), vandq_u32(a1, b1))) != 0;
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
            const __m128i* pa = reinterpret_cast<const __m128i*>(&a);
            const __m128i* pb = reinterpret_cast<const __m128i*>(&b);
            const __m128i o0 = _mm_and_si128(_mm_loadu_si128(pa), _mm_loadu_si128(pb));
            const __m128i o1 = _mm_and_si128(_mm_loadu_si128(pa + 1), _mm_loadu_si128(pb + 1));
            const __m128i z = _mm_setzero_si128();
            return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(o0, o1), z)) != 0xFFFF;
#endif
        }
        return (a & b).any();
    }

    bool Exchange(std::size_t id, bool new_value) const noexcept {
        const bool is_dirty = (*flags)[id];
        if (is_dirty != new_value) {
            (*flags)[id] = new_value;
        }
        return is_dirty;
    }

    struct StencilProperties {
        uint32_t ref = 0;
        uint32_t write_mask = 0;
        uint32_t compare_mask = 0;
    };

    VideoCommon::IR::DirtyState::Flags* flags;
    VideoCommon::IR::DirtyState::Flags default_flags;
    VideoCommon::IR::DirtyState::Flags invalidation_flags;
    VideoCommon::IR::DirtyState::Flags dynamic_flags;
    VideoCommon::IR::Topology current_topology = INVALID_TOPOLOGY;
    StencilProperties front{};
    StencilProperties back{};
    bool stencil_reset = false;
    uint8_t last_depth_bias_enable = UNKNOWN_BOOL;
};

} // namespace Vulkan
