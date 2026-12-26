// SPDX-FileCopyrightText: Copyright 2026 NxEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>

#include <boost/container/static_vector.hpp>

#include <cstdint>
#include "yuzu_shader_recompiler/frontend/ir/attribute.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/varying_state.h"

// On hosts without geometry shaders, the vertex and geometry stages of a draw run as compute
// shaders. The vertex stage pulls its attributes from the vertex buffers and writes its outputs to
// a storage buffer, the geometry stage reads them back and writes the vertices it emits with a
// strip index buffer, and a generated vertex shader feeds the result to the rasterizer.

namespace Shader {

/// Invocations per workgroup of the stages running as compute
inline constexpr uint32_t VTG_LOCAL_SIZE = 32;

/// Index marking the end of a strip in the generated index buffer
inline constexpr uint32_t VTG_RESTART_INDEX = 0xffffffff;

/// Words of the buffer describing the draw to the stages running as compute
namespace VtgDrawInfo {
inline constexpr uint32_t VERTEX_COUNT = 0;
inline constexpr uint32_t INSTANCE_COUNT = 1;
inline constexpr uint32_t BASE_VERTEX = 2;
inline constexpr uint32_t BASE_INSTANCE = 3;
/// Bytes per index, zero on non indexed draws
inline constexpr uint32_t INDEX_SIZE = 4;
/// Byte offset of the first index inside the bound index buffer
inline constexpr uint32_t INDEX_OFFSET = 5;
inline constexpr uint32_t PRIMITIVE_COUNT = 6;
inline constexpr uint32_t INDEX_MASK = 7;
/// First word of the four words describing each vertex attribute
inline constexpr uint32_t ATTRIBUTES = 8;
inline constexpr uint32_t ATTRIBUTE_OFFSET = 0;
inline constexpr uint32_t ATTRIBUTE_STRIDE = 1;
inline constexpr uint32_t ATTRIBUTE_INSTANCED = 2;
inline constexpr uint32_t ATTRIBUTE_DIVISOR = 3;
inline constexpr uint32_t ATTRIBUTE_WORDS = 4;
inline constexpr uint32_t NUM_ATTRIBUTES = 32;
/// Vertices captured by transform feedback for each instance
inline constexpr uint32_t XFB_VERTICES = ATTRIBUTES + NUM_ATTRIBUTES * ATTRIBUTE_WORDS;
/// Vertices captured by transform feedback for the whole draw, zero when none fits
inline constexpr uint32_t XFB_TOTAL = XFB_VERTICES + 1;
/// Byte offset where each transform feedback buffer receives the first vertex of the draw
inline constexpr uint32_t XFB_OFFSETS = XFB_TOTAL + 1;
inline constexpr uint32_t NUM_XFB_BUFFERS = 4;
inline constexpr uint32_t NUM_WORDS = XFB_OFFSETS + NUM_XFB_BUFFERS;
} // namespace VtgDrawInfo

enum class VtgComponentType : uint8_t {
    Disabled,
    Float,
    UNorm,
    SNorm,
    UInt,
    SInt,
    UScaled,
    SScaled,
};

struct VtgVertexAttribute {
    VtgComponentType type{VtgComponentType::Disabled};
    /// Vertex buffer the attribute is read from
    uint8_t buffer{};
    uint8_t components{};
    /// Bits per component, zero when the components are packed in a single word
    uint8_t bits{};
    /// Bit position and size of each component of a packed format
    std::array<uint8_t, 4> packed_offsets{};
    std::array<uint8_t, 4> packed_bits{};
};

using VtgVertexInputs = std::array<VtgVertexAttribute, VtgDrawInfo::NUM_ATTRIBUTES>;

/// Primitives assembled from the vertices produced by the vertex stage
enum class VtgTopology : uint8_t {
    Points,
    Lines,
    LineLoop,
    LineStrip,
    Triangles,
    TriangleStrip,
    TriangleFan,
    Quads,
    QuadStrip,
    LinesAdjacency,
    LineStripAdjacency,
    TrianglesAdjacency,
    TriangleStripAdjacency,
};

/// Number of primitives the geometry stage receives from a number of vertices
[[nodiscard]] constexpr uint32_t VtgPrimitiveCount(VtgTopology topology, uint32_t count) noexcept {
    switch (topology) {
    case VtgTopology::Points:
        return count;
    case VtgTopology::Lines:
        return count / 2;
    case VtgTopology::LineLoop:
        return count >= 2 ? count : 0;
    case VtgTopology::LineStrip:
        return count >= 2 ? count - 1 : 0;
    case VtgTopology::Triangles:
        return count / 3;
    case VtgTopology::TriangleStrip:
    case VtgTopology::TriangleFan:
        return count >= 3 ? count - 2 : 0;
    case VtgTopology::Quads:
        return (count / 4) * 2;
    case VtgTopology::QuadStrip:
        return count >= 4 ? ((count - 2) / 2) * 2 : 0;
    case VtgTopology::LinesAdjacency:
        return count / 4;
    case VtgTopology::LineStripAdjacency:
        return count >= 4 ? count - 3 : 0;
    case VtgTopology::TrianglesAdjacency:
        return count / 6;
    case VtgTopology::TriangleStripAdjacency:
        return count >= 6 ? (count - 4) / 2 : 0;
    }
    return 0;
}

/// Vertex produced by the vertex stage used as a vertex of a primitive
[[nodiscard]] constexpr uint32_t VtgPrimitiveVertex(VtgTopology topology, uint32_t primitive, uint32_t vertex,
                                               uint32_t count) noexcept {
    switch (topology) {
    case VtgTopology::Points:
        return primitive;
    case VtgTopology::Lines:
        return primitive * 2 + vertex;
    case VtgTopology::LineLoop:
        return count != 0 ? (primitive + vertex) % count : 0;
    case VtgTopology::LineStrip:
    case VtgTopology::LineStripAdjacency:
        return primitive + vertex;
    case VtgTopology::Triangles:
        return primitive * 3 + vertex;
    case VtgTopology::TriangleStrip: {
        // Odd triangles swap their last two vertices to keep the winding
        const uint32_t odd{primitive & 1};
        const uint32_t offset{vertex == 0 ? 0U : (vertex == 1 ? 1U + odd : 2U - odd)};
        return primitive + offset;
    }
    case VtgTopology::TriangleFan:
        return vertex == 0 ? 0 : primitive + vertex;
    case VtgTopology::Quads: {
        // Each quad is the triangles (0, 1, 2) and (0, 2, 3)
        const uint32_t second{primitive & 1};
        const uint32_t base{(primitive / 2) * 4};
        return vertex == 0 ? base : base + vertex + second;
    }
    case VtgTopology::QuadStrip: {
        // Each quad is the triangles (0, 1, 3) and (0, 3, 2)
        const uint32_t second{primitive & 1};
        const uint32_t base{(primitive / 2) * 2};
        const uint32_t offset{vertex == 0 ? 0U : (vertex == 1 ? 1U + second * 2U : 3U - second)};
        return base + offset;
    }
    case VtgTopology::LinesAdjacency:
        return primitive * 4 + vertex;
    case VtgTopology::TrianglesAdjacency:
        return primitive * 6 + vertex;
    case VtgTopology::TriangleStripAdjacency:
        return primitive * 2 + vertex;
    }
    return 0;
}

/// Layout in words of a vertex in the buffers shared between stages
struct VtgVaryingLayout {
    static constexpr uint32_t POSITION_WORDS = 4;
    static constexpr uint32_t GENERIC_WORDS = 4;
    static constexpr uint32_t CLIP_DISTANCE_WORDS = 8;
    static constexpr uint32_t NUM_GENERICS = 32;

    std::array<int32_t, NUM_GENERICS> generics{};
    int32_t point_size{-1};
    int32_t clip_distances{-1};
    int32_t layer{-1};
    int32_t viewport_index{-1};
    uint32_t stride{};

    explicit VtgVaryingLayout() {
        generics.fill(-1);
    }

    explicit VtgVaryingLayout(const VaryingState& stores) : VtgVaryingLayout() {
        stride = POSITION_WORDS;
        for (size_t index = 0; index < NUM_GENERICS; ++index) {
            if (stores.Generic(index)) {
                generics[index] = static_cast<int32_t>(stride);
                stride += GENERIC_WORDS;
            }
        }
        const auto reserve{[this](bool used, uint32_t words) {
            const int32_t offset{used ? static_cast<int32_t>(stride) : -1};
            stride += used ? words : 0;
            return offset;
        }};
        point_size = reserve(stores[IR::Attribute::PointSize], 1);
        clip_distances = reserve(stores.ClipDistances(), CLIP_DISTANCE_WORDS);
        layer = reserve(stores[IR::Attribute::Layer], 1);
        viewport_index = reserve(stores[IR::Attribute::ViewportIndex], 1);
    }

    /// Word offset of an attribute inside a vertex, if the layout has it
    [[nodiscard]] std::optional<uint32_t> Offset(IR::Attribute attribute) const {
        const auto at{[](int32_t base, uint32_t element) -> std::optional<uint32_t> {
            return base < 0 ? std::nullopt : std::optional<uint32_t>{static_cast<uint32_t>(base) + element};
        }};
        if (attribute >= IR::Attribute::PositionX && attribute <= IR::Attribute::PositionW) {
            return static_cast<uint32_t>(attribute) - static_cast<uint32_t>(IR::Attribute::PositionX);
        }
        if (IR::IsGeneric(attribute)) {
            return at(generics[IR::GenericAttributeIndex(attribute)],
                      IR::GenericAttributeElement(attribute));
        }
        if (attribute >= IR::Attribute::ClipDistance0 && attribute <= IR::Attribute::ClipDistance7) {
            return at(clip_distances, static_cast<uint32_t>(attribute) -
                                          static_cast<uint32_t>(IR::Attribute::ClipDistance0));
        }
        switch (attribute) {
        case IR::Attribute::PointSize:
            return at(point_size, 0);
        case IR::Attribute::Layer:
            return at(layer, 0);
        case IR::Attribute::ViewportIndex:
            return at(viewport_index, 0);
        default:
            return std::nullopt;
        }
    }
};

/// Where transform feedback captures the outputs of a vertex stage, for hosts without it
struct VtgTransformFeedback {
    struct Target {
        /// Buffer receiving the attribute, negative when it is not captured
        int8_t buffer{-1};
        /// Byte offset of the attribute inside a captured vertex
        uint16_t offset{};
    };

    /// Primitives whose vertices are captured, each one in turn
    VtgTopology topology{};
    /// Bytes between two vertices captured into each buffer, zero when the buffer is unused
    std::array<uint32_t, VtgDrawInfo::NUM_XFB_BUFFERS> strides{};
    /// Indexed by attribute
    std::array<Target, 256> targets{};
};

/// Vertices transform feedback captures from each primitive of a topology, zero when it is not
/// supported
[[nodiscard]] constexpr uint32_t VtgCapturedVertices(VtgTopology topology) noexcept {
    switch (topology) {
    case VtgTopology::Points:
        return 1;
    case VtgTopology::Lines:
    case VtgTopology::LineLoop:
    case VtgTopology::LineStrip:
        return 2;
    case VtgTopology::Triangles:
    case VtgTopology::TriangleStrip:
    case VtgTopology::TriangleFan:
    case VtgTopology::Quads:
    case VtgTopology::QuadStrip:
        return 3;
    default:
        return 0;
    }
}

/// Storage buffers added to a vertex stage running as compute
struct VtgVertexBindings {
    /// Index of the first added storage buffer descriptor
    uint32_t base{};
    uint32_t draw_info{};
    uint32_t output{};
    uint32_t index_buffer{};
    /// Vertex buffers read by the stage and the storage buffer each one is bound to
    boost::container::static_vector<std::pair<uint8_t, uint32_t>, VtgDrawInfo::NUM_ATTRIBUTES> vertex_buffers;
    /// Transform feedback buffers written by the stage, after the vertex buffers
    std::array<uint32_t, VtgDrawInfo::NUM_XFB_BUFFERS> xfb_buffers{};
};

/// Storage buffers added to a geometry stage running as compute
struct VtgGeometryBindings {
    /// Index of the first added storage buffer descriptor
    uint32_t base{};
    uint32_t draw_info{};
    uint32_t input{};
    uint32_t output{};
    uint32_t index_buffer{};
    /// Vertices and indices reserved for each input primitive
    uint32_t vertices_per_primitive{};
    uint32_t indices_per_primitive{};
    OutputTopology output_topology{};
};

} // namespace Shader
