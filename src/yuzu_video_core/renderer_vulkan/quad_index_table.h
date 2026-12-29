// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "yuzu_video_core/buffer_cache/index_expansion.h"

namespace Vulkan {

using VideoCommon::QuadCorners;
using VideoCommon::QuadCount;
using VideoCommon::QuadStep;

/// Quad of the index table where a draw from vertex `first` starts. The table has four parts whose
/// quads start at vertices 0 to 3, each with the quads of table_vertices vertices. Within a part the
/// quads of a list are four vertices apart, and those of a strip two.
[[nodiscard]] constexpr size_t QuadTableStart(uint32_t table_vertices, uint32_t first,
                                              bool is_strip) noexcept {
    const uint32_t part = first % 4;
    const uint32_t quads_before = (first - part) / (is_strip ? 2 : 4);
    return size_t{part} * QuadCount(table_vertices, is_strip) + quads_before;
}

/// The corners as vulkan_quad_indexed.comp takes them: 2 bits each, the first in the low bits.
[[nodiscard]] constexpr uint32_t PackQuadCorners(const std::array<uint32_t, 6>& corners) noexcept {
    uint32_t packed = 0;
    for (size_t i = 0; i < corners.size(); ++i) {
        packed |= corners[i] << (i * 2);
    }
    return packed;
}

} // namespace Vulkan
