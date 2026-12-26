// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>

#include <cstdint>

namespace Vulkan {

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

} // namespace Vulkan
