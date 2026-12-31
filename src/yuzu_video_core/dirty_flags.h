// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <initializer_list>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#elif defined(_M_ARM64) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <cstdint>
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace VideoCommon::Dirty {

enum : uint8_t {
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
    std::array<IR::DirtyState::Flags, IR::NumStateGroups>;

void SetGroupFlags(GroupFlags& table, IR::StateGroup group, std::initializer_list<int> flags);

/// The common flags of every group. A backend adds its own.
GroupFlags CommonGroupFlags();

/// Groups that no pipeline key reads, on any device
constexpr IR::GroupMask NotInPipelineKey =
    IR::GroupRange(IR::StateGroup::Color0, IR::StateGroup::OutputSlots) |
    IR::GroupRange(IR::StateGroup::ViewportRects, IR::StateGroup::Scissors) |
    IR::GroupBit(IR::StateGroup::VertexBuffers) | IR::GroupBit(IR::StateGroup::LineWidth) |
    IR::GroupBit(IR::StateGroup::DepthBias) | IR::GroupBit(IR::StateGroup::RestartIndex) |
    IR::GroupBit(IR::StateGroup::SampleCounter) | IR::GroupBit(IR::StateGroup::StencilValues) |
    IR::GroupBit(IR::StateGroup::DepthBounds) | IR::GroupBit(IR::StateGroup::BlendConstants) |
    IR::GroupBit(IR::StateGroup::CaptureBuffers) | IR::GroupBit(IR::StateGroup::IndexBuffer);

/// Extracts the 32-bit mask of dirty vertex buffers [VertexBuffer0..VertexBuffer31].
[[nodiscard]] inline uint32_t VertexBufferDirtyMask(
    const IR::DirtyState::Flags& flags) noexcept {
    using Flags = IR::DirtyState::Flags;
    static_assert(VertexBuffer0 + 32 <= 64);
    if constexpr (sizeof(Flags) == 32 && std::endian::native == std::endian::little) {
        uint64_t word0;
        std::memcpy(&word0, &flags, sizeof(word0));
        return static_cast<uint32_t>(word0 >> VertexBuffer0);
    } else {
        return static_cast<uint32_t>(
            ((flags >> VertexBuffer0) & Flags{(uint64_t{1} << 32) - 1}).to_ullong());
    }
}

/// Sets the flags of what changed in the blocks.
/// @param dynamic_groups Groups of the pipeline key that are dynamic state on this device
inline void AddChanges(IR::DirtyState& dirty, const IR::StateChanges& changes,
                       const GroupFlags& group_flags, IR::GroupMask dynamic_groups) {
    if (changes.groups == IR::GroupBit(IR::StateGroup::IndexBuffer)) [[likely]] {
        dirty.flags[IndexBuffer] = true;
        return;
    }
    using Flags = IR::DirtyState::Flags;
    if constexpr (sizeof(Flags) == 32 && std::endian::native == std::endian::little) {
        alignas(16) uint64_t dst[4];
        std::memcpy(dst, &dirty.flags, 32);
        dst[0] |= static_cast<uint64_t>(changes.vertex_buffers) << VertexBuffer0;
#if defined(_M_X64) || defined(__x86_64__)
        __m128i lo = _mm_load_si128(reinterpret_cast<const __m128i*>(dst));
        __m128i hi = _mm_load_si128(reinterpret_cast<const __m128i*>(dst + 2));
        for (IR::GroupMask groups = changes.groups; groups != 0; groups &= groups - 1) {
            const __m128i* src = reinterpret_cast<const __m128i*>(
                &group_flags[static_cast<std::size_t>(std::countr_zero(groups))]);
            lo = _mm_or_si128(lo, _mm_loadu_si128(src));
            hi = _mm_or_si128(hi, _mm_loadu_si128(src + 1));
        }
        _mm_store_si128(reinterpret_cast<__m128i*>(dst), lo);
        _mm_store_si128(reinterpret_cast<__m128i*>(dst + 2), hi);
#elif defined(_M_ARM64) || defined(__aarch64__)
        uint64x2_t lo = vld1q_u64(dst);
        uint64x2_t hi = vld1q_u64(dst + 2);
        for (IR::GroupMask groups = changes.groups; groups != 0; groups &= groups - 1) {
            alignas(16) uint64_t tmp[4];
            std::memcpy(tmp, &group_flags[static_cast<std::size_t>(std::countr_zero(groups))], 32);
            lo = vorrq_u64(lo, vld1q_u64(tmp));
            hi = vorrq_u64(hi, vld1q_u64(tmp + 2));
        }
        vst1q_u64(dst, lo);
        vst1q_u64(dst + 2, hi);
#else
        for (IR::GroupMask groups = changes.groups; groups != 0; groups &= groups - 1) {
            uint64_t tmp[4];
            std::memcpy(tmp, &group_flags[static_cast<std::size_t>(std::countr_zero(groups))], 32);
            dst[0] |= tmp[0];
            dst[1] |= tmp[1];
            dst[2] |= tmp[2];
            dst[3] |= tmp[3];
        }
#endif
        std::memcpy(&dirty.flags, dst, 32);
    } else {
        Flags added = Flags{changes.vertex_buffers} << VertexBuffer0;
        for (IR::GroupMask groups = changes.groups; groups != 0; groups &= groups - 1) {
            added |= group_flags[static_cast<std::size_t>(std::countr_zero(groups))];
        }
        dirty.flags |= added;
    }
    const IR::GroupMask key_groups = changes.groups & ~NotInPipelineKey;
    dirty.pipeline_key_changed |= (key_groups & ~dynamic_groups) != 0;
    dirty.recipe_changes |= key_groups;
}

} // namespace VideoCommon::Dirty
