// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

namespace Vulkan {

/// Quads of a quad list or strip of num_vertices vertices.
[[nodiscard]] constexpr uint32_t QuadCount(uint32_t num_vertices, bool is_strip) noexcept {
    if (num_vertices < 4) {
        return 0;
    }
    return is_strip ? (num_vertices - 2) / 2 : num_vertices / 4;
}

/// Quad of the index table where a draw from vertex `first` starts. The table has four parts whose
/// quads start at vertices 0 to 3, each with the quads of table_vertices vertices. Within a part the
/// quads of a list are four vertices apart, and those of a strip two.
[[nodiscard]] constexpr size_t QuadTableStart(uint32_t table_vertices, uint32_t first,
                                              bool is_strip) noexcept {
    const uint32_t part = first % 4;
    const uint32_t quads_before = (first - part) / (is_strip ? 2 : 4);
    return size_t{part} * QuadCount(table_vertices, is_strip) + quads_before;
}

} // namespace Vulkan
