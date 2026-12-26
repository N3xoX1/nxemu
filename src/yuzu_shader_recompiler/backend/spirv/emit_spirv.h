// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include <bit>

#include <array>
#include <cstdint>
#include "yuzu_shader_recompiler/backend/bindings.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/profile.h"
#include "yuzu_shader_recompiler/runtime_info.h"

namespace Shader::Backend::SPIRV {

constexpr uint32_t NUM_TEXTURE_SCALING_WORDS = 4;
constexpr uint32_t NUM_IMAGE_SCALING_WORDS = 2;
constexpr uint32_t NUM_TEXTURE_AND_IMAGE_SCALING_WORDS =
    NUM_TEXTURE_SCALING_WORDS + NUM_IMAGE_SCALING_WORDS;

struct RescalingLayout {
    alignas(16) std::array<uint32_t, NUM_TEXTURE_SCALING_WORDS> rescaling_textures;
    alignas(16) std::array<uint32_t, NUM_IMAGE_SCALING_WORDS> rescaling_images;
    uint32_t down_factor;
    /// Four bits per pixel local texture read: the color attachment it reads, or 0xF for none
    uint32_t attachment_reads;
};
struct RenderAreaLayout {
    // Guest width and height, scaled height for FragCoord, and the lower-left origin flag.
    std::array<float, 4> render_area;
};
constexpr uint32_t RESCALING_LAYOUT_WORDS_OFFSET = offsetof(RescalingLayout, rescaling_textures);
constexpr uint32_t RESCALING_LAYOUT_DOWN_FACTOR_OFFSET = offsetof(RescalingLayout, down_factor);
constexpr uint32_t RESCALING_LAYOUT_ATTACHMENT_READS_OFFSET =
    offsetof(RescalingLayout, attachment_reads);
constexpr uint32_t NO_ATTACHMENT_READS = ~0U;

// Compute shaders whose every store goes to a written storage or image buffer set one bit per
// device page they write, so readbacks copy those pages instead of the whole bound range. Each
// written binding, in descriptor order, has a slot of two push constant words: its first page,
// and its offset in that page plus the log2 of its texel size, shifted by 16.
constexpr uint32_t MAX_WRITE_TRACK_SLOTS = 12;
constexpr uint32_t WRITE_TRACK_OFFSET = 32;
constexpr uint32_t WRITE_TRACK_PAGE_BITS = 12;
constexpr uint32_t WRITE_TRACK_ADDRESS_BITS = 34;
constexpr uint32_t WRITE_TRACK_WORDS = 1U << (WRITE_TRACK_ADDRESS_BITS - WRITE_TRACK_PAGE_BITS - 5);
constexpr uint32_t WRITE_TRACK_DISABLED = ~0U;
static_assert(WRITE_TRACK_OFFSET >= offsetof(RescalingLayout, down_factor));
static_assert(WRITE_TRACK_OFFSET + MAX_WRITE_TRACK_SLOTS * 2 * sizeof(uint32_t) <= 128);
// Render-area dimensions must not alias texture/image scaling masks.
struct GraphicsPushConstants {
    RescalingLayout scaling{};
    RenderAreaLayout area{};
};
constexpr uint32_t RENDERAREA_LAYOUT_OFFSET = offsetof(GraphicsPushConstants, area);
static_assert(RENDERAREA_LAYOUT_OFFSET >= sizeof(RescalingLayout));
static_assert(sizeof(GraphicsPushConstants) <= 128);

/// Words per pointer window: base address low, base address high, size, padding
constexpr uint32_t NUM_POINTER_WINDOW_WORDS = 4;
using PointerWindowWords = std::array<uint32_t, NUM_POINTER_WINDOW_WORDS * NUM_POINTER_WINDOWS>;
/// The storage buffer windows over global memory reached through loaded pointers follow the
/// graphics push constants
constexpr uint32_t POINTER_WINDOWS_LAYOUT_OFFSET = sizeof(GraphicsPushConstants);
constexpr uint32_t GRAPHICS_PUSH_CONSTANTS_SIZE =
    POINTER_WINDOWS_LAYOUT_OFFSET + static_cast<uint32_t>(sizeof(PointerWindowWords));
static_assert(POINTER_WINDOWS_LAYOUT_OFFSET % 16 == 0);
// Within the 128 bytes of push constants every Vulkan device supports
static_assert(GRAPHICS_PUSH_CONSTANTS_SIZE <= 128);
/// The push constants of a stage that searches pointer windows, for backends that send the whole
/// block at once
struct GraphicsPushConstantsWithWindows {
    GraphicsPushConstants base{};
    PointerWindowWords pointer_windows{};
};
static_assert(offsetof(GraphicsPushConstantsWithWindows, pointer_windows) ==
              POINTER_WINDOWS_LAYOUT_OFFSET);
static_assert(sizeof(GraphicsPushConstantsWithWindows) == GRAPHICS_PUSH_CONSTANTS_SIZE);
inline GraphicsPushConstants MakeGraphicsPushConstants(
    const std::array<uint32_t, NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>& masks, float down_factor,
    uint32_t attachment_reads, const std::array<float, 4>& area) {
    GraphicsPushConstants data{};
    for (size_t i = 0; i < NUM_TEXTURE_SCALING_WORDS; ++i)
        data.scaling.rescaling_textures[i] = masks[i];
    for (size_t i = 0; i < NUM_IMAGE_SCALING_WORDS; ++i)
        data.scaling.rescaling_images[i] = masks[NUM_TEXTURE_SCALING_WORDS + i];
    data.scaling.down_factor = std::bit_cast<uint32_t>(down_factor);
    data.scaling.attachment_reads = attachment_reads;
    data.area.render_area = area;
    return data;
}

[[nodiscard]] std::vector<uint32_t> EmitSPIRV(const Profile& profile, const RuntimeInfo& runtime_info,
                                         IR::Program& program, Bindings& bindings);

[[nodiscard]] inline std::vector<uint32_t> EmitSPIRV(const Profile& profile, IR::Program& program) {
    Bindings binding;
    return EmitSPIRV(profile, {}, program, binding);
}

} // namespace Shader::Backend::SPIRV
