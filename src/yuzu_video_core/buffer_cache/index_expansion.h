// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace VideoCommon {

/// Topologies some host APIs don't draw: their vertices are listed again as triangles or lines.
enum class IndexExpansion : uint8_t {
    None,
    Quads,
    QuadStrip,
    TriangleFan, ///< Polygons too
    LineLoop,
};

/// Quads of a quad list or strip of num_vertices vertices.
[[nodiscard]] constexpr uint32_t QuadCount(uint32_t num_vertices, bool is_strip) noexcept {
    if (num_vertices < 4) {
        return 0;
    }
    return is_strip ? (num_vertices - 2) / 2 : num_vertices / 4;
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
/// The index conversion shader of Metal has the corners of a first vertex that provokes.
[[nodiscard]] constexpr std::array<uint32_t, 6> QuadCorners(bool is_strip,
                                                            bool provoking_last) noexcept {
    if (is_strip) {
        return provoking_last ? std::array<uint32_t, 6>{0, 1, 3, 2, 0, 3}
                              : std::array<uint32_t, 6>{0, 1, 3, 0, 3, 2};
    }
    return provoking_last ? std::array<uint32_t, 6>{0, 1, 3, 1, 2, 3}
                          : std::array<uint32_t, 6>{0, 1, 2, 0, 2, 3};
}

/// Indices that @p count vertices give. Computed on 64 bits: the count comes from the guest.
[[nodiscard]] constexpr uint64_t ExpandedIndexCount(IndexExpansion expansion,
                                                    uint64_t count) noexcept {
    switch (expansion) {
    case IndexExpansion::Quads:
        return count / 4 * 6;
    case IndexExpansion::QuadStrip:
        return count >= 4 ? (count - 2) / 2 * 6 : 0;
    case IndexExpansion::TriangleFan:
        return count >= 3 ? (count - 2) * 3 : 0;
    case IndexExpansion::LineLoop:
        return count >= 2 ? count + 1 : 0;
    case IndexExpansion::None:
        break;
    }
    return count;
}

/// Writes the ExpandedIndexCount(expansion, count) indices of @p count vertices, vertex(i) being the
/// i-th one.
template <typename Vertex>
void ExpandIndices(IndexExpansion expansion, bool provoking_last, uint32_t count, uint32_t* out,
                   Vertex&& vertex) {
    const uint64_t total = ExpandedIndexCount(expansion, count);
    switch (expansion) {
    case IndexExpansion::Quads:
    case IndexExpansion::QuadStrip: {
        const bool strip = expansion == IndexExpansion::QuadStrip;
        const std::array<uint32_t, 6> corners = QuadCorners(strip, provoking_last);
        const uint32_t stride = QuadStep(strip);
        const uint32_t quads = static_cast<uint32_t>(total / 6);
        for (uint32_t quad = 0; quad < quads; ++quad) {
            const uint32_t base = quad * stride;
            const std::array<uint32_t, 4> values{vertex(base), vertex(base + 1), vertex(base + 2),
                                                 vertex(base + 3)};
            for (const uint32_t corner : corners) {
                *out++ = values[corner];
            }
        }
        break;
    }
    case IndexExpansion::TriangleFan: {
        // Every triangle shares the first vertex
        const uint32_t triangles = static_cast<uint32_t>(total / 3);
        const uint32_t center = triangles != 0 ? vertex(0) : 0;
        for (uint32_t triangle = 0; triangle < triangles; ++triangle) {
            *out++ = center;
            *out++ = vertex(triangle + 1);
            *out++ = vertex(triangle + 2);
        }
        break;
    }
    case IndexExpansion::LineLoop:
        if (total == 0) {
            break;
        }
        [[fallthrough]];
    case IndexExpansion::None:
        for (uint32_t i = 0; i < count; ++i) {
            *out++ = vertex(i);
        }
        if (expansion == IndexExpansion::LineLoop) {
            *out = vertex(0);
        }
        break;
    }
}

/// Same from the guest's indices of @p index_size bytes, with @p base added to each.
inline void ExpandGuestIndices(IndexExpansion expansion, bool provoking_last,
                               const uint8_t* source, uint32_t index_size, uint32_t count,
                               uint32_t base, uint32_t* out) {
    const auto expand = [&]<typename T>(T) {
        ExpandIndices(expansion, provoking_last, count, out, [source, base](uint32_t at) {
            T value;
            std::memcpy(&value, source + size_t{at} * sizeof(T), sizeof(T));
            return static_cast<uint32_t>(value) + base;
        });
    };
    switch (index_size) {
    case 1:
        return expand(uint8_t{});
    case 2:
        return expand(uint16_t{});
    default:
        return expand(uint32_t{});
    }
}

/// Widens 8-bit indices. With @p restart, those equal to @p marker become the all-ones value on which
/// the host APIs restart a primitive.
inline void WidenIndices(std::span<const uint8_t> indices, bool restart, uint8_t marker,
                         uint16_t* out) {
    if (!restart) {
        for (const uint8_t index : indices) {
            *out++ = index;
        }
        return;
    }
    for (const uint8_t index : indices) {
        *out++ = index == marker ? uint16_t{0xFFFF} : uint16_t{index};
    }
}

} // namespace VideoCommon
