// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "common/math_util.h"
#include "yuzu_video_core/area_sampling.h"
#include "yuzu_video_core/fsr.h"
#include "yuzu_video_core/present.h"

namespace VideoCore {

struct ScreenRectVertex {
    ScreenRectVertex() = default;
    explicit ScreenRectVertex(float x, float y, float u, float v) : position{{x, y}}, tex_coord{{u, v}} {}

    std::array<float, 2> position;
    std::array<float, 2> tex_coord;
};

static inline std::array<float, 4> MakeOrthographicTransform(float width, float height) {
    return {2.f / width, 2.f / height, -1.f, -1.f};
}

struct PresentPushConstants {
    std::array<float, 4> transform;
    std::array<ScreenRectVertex, 4> vertices;
    std::array<uint32_t, 12> filter_constants{};
};

static_assert(sizeof(PresentPushConstants) == 128);
static_assert(offsetof(PresentPushConstants, vertices) == 16);
static_assert(offsetof(PresentPushConstants, filter_constants) == 80);
static_assert(sizeof(PresentPushConstants) <= 128, "Push constants are too large");

/// Draws the source over @p screen, in a target of the given size. The texture coordinates are the
/// ones of Tegra::ScreenTexCoords.
static inline void SetPresentRect(PresentPushConstants& constants, uint32_t target_width,
                                  uint32_t target_height,
                                  const Common::Rectangle<uint32_t>& screen,
                                  const std::array<std::array<float, 2>, 4>& uv) {
    const float x = static_cast<float>(screen.left);
    const float y = static_cast<float>(screen.top);
    const float w = static_cast<float>(screen.GetWidth());
    const float h = static_cast<float>(screen.GetHeight());
    constants.transform = MakeOrthographicTransform(static_cast<float>(target_width),
                                                    static_cast<float>(target_height));
    constants.vertices = {ScreenRectVertex(x, y, uv[0][0], uv[0][1]),
                          ScreenRectVertex(x + w, y, uv[1][0], uv[1][1]),
                          ScreenRectVertex(x, y + h, uv[2][0], uv[2][1]),
                          ScreenRectVertex(x + w, y + h, uv[3][0], uv[3][1])};
}

/// Constants of present_area.frag.
static inline void SetAreaConstants(PresentPushConstants& constants, uint32_t width,
                                    uint32_t height, const Common::Rectangle<float>& crop,
                                    uint32_t output_width, uint32_t output_height) {
    const std::array<float, 4> area{std::abs(crop.right - crop.left) * width / output_width,
                                    std::abs(crop.bottom - crop.top) * height / output_height,
                                    1.0f / width, 1.0f / height};
    for (size_t i = 0; i < area.size(); ++i) {
        constants.filter_constants[i] = std::bit_cast<uint32_t>(area[i]);
    }
    constants.filter_constants[4] =
        AreaSamplingGrid(width, height, crop.left, crop.top, crop.right, crop.bottom,
                         output_width, output_height);
}

/// Constants of catmull_rom.glsl: an unscaled source is read as is, and the fast variants use
/// fewer samples.
static inline void SetCatmullRomConstants(PresentPushConstants& constants, ScalingFilter filter,
                                          uint32_t width, uint32_t height,
                                          const Common::Rectangle<float>& crop,
                                          uint32_t output_width, uint32_t output_height) {
    constants.filter_constants[1] =
        CanUseNativeRcas(width, height, crop, output_width, output_height) ? 1U : 0U;
    if (filter == ScalingFilter::CatmullRomFast || filter == ScalingFilter::CasCatmullRomFast) {
        constants.filter_constants[1] |= 2U;
    }
}

/// Constants of present_easu.frag.
static inline void SetEasuConstants(PresentPushConstants& constants, uint32_t width,
                                    uint32_t height, const Common::Rectangle<float>& crop,
                                    uint32_t output_width, uint32_t output_height) {
    std::array<uint32_t, 16> easu{};
    const float input_width = static_cast<float>(width);
    const float input_height = static_cast<float>(height);
    ::FSR::FsrEasuConOffset(easu.data(), easu.data() + 4, easu.data() + 8, easu.data() + 12,
                            (crop.right - crop.left) * input_width,
                            (crop.bottom - crop.top) * input_height, input_width, input_height,
                            static_cast<float>(output_width), static_cast<float>(output_height),
                            crop.left * input_width, crop.top * input_height);
    std::copy_n(easu.begin(), constants.filter_constants.size(),
                constants.filter_constants.begin());
}

/// Constants of present_rcas.frag.
static inline void SetRcasConstants(PresentPushConstants& constants, SharpeningStrength strength) {
    ::FSR::FsrRcasConFromStrength(constants.filter_constants.data(), strength);
}

/// Constants of present_cas.frag.
static inline void SetCasConstants(PresentPushConstants& constants, SharpeningStrength strength) {
    constants.filter_constants[0] = std::bit_cast<uint32_t>(strength.CasUniform());
}

} // namespace VideoCore
