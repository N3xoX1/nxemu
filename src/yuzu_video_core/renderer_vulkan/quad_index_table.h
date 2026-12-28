// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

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

/// Vertices from the start of a quad to the start of the next one.
[[nodiscard]] constexpr uint32_t QuadStep(bool is_strip) noexcept {
    return is_strip ? 2 : 4;
}

/// Vertices of a quad that its two triangles are made of. Going around a quad of a list takes its
/// vertices in order, and a quad of a strip 0, 1, 3, 2: both triangles go the same way around, so
/// they face as the quad does. Flat values come from the first vertex of a quad or from its last,
/// which starts or ends both triangles. The hardware splits quads from the first vertex to the
/// opposite one: only a list whose last vertex provokes has to be split along the other diagonal.
[[nodiscard]] constexpr std::array<uint32_t, 6> QuadCorners(bool is_strip,
                                                            bool provoking_last) noexcept {
    if (is_strip) {
        return provoking_last ? std::array<uint32_t, 6>{0, 1, 3, 2, 0, 3}
                              : std::array<uint32_t, 6>{0, 1, 3, 0, 3, 2};
    }
    return provoking_last ? std::array<uint32_t, 6>{0, 1, 3, 1, 2, 3}
                          : std::array<uint32_t, 6>{0, 1, 2, 0, 2, 3};
}

/// The corners as vulkan_quad_indexed.comp takes them: 2 bits each, the first in the low bits.
[[nodiscard]] constexpr uint32_t PackQuadCorners(const std::array<uint32_t, 6>& corners) noexcept {
    uint32_t packed = 0;
    for (size_t i = 0; i < corners.size(); ++i) {
        packed |= corners[i] << (i * 2);
    }
    return packed;
}

/// Writes the triangles of `quads` quads whose indices, of type T, start at `indices`.
template <typename T>
void ExpandQuadIndices(const uint8_t* indices, size_t quads, uint32_t step,
                       const std::array<uint32_t, 6>& corners, uint32_t* out) noexcept {
    for (size_t quad = 0; quad < quads; ++quad) {
        T vertices[4];
        std::memcpy(vertices, indices + quad * step * sizeof(T), sizeof(vertices));
        for (const uint32_t corner : corners) {
            *out++ = vertices[corner];
        }
    }
}

} // namespace Vulkan
