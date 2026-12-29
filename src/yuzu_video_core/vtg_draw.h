// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>

#include <cstdint>
#include "yuzu_shader_recompiler/vtg_as_compute.h"
#include "yuzu_video_core/ir/draw_blocks.h"

namespace VideoCommon {

/// Size of what the vertex and geometry stages write when they run as compute
struct VtgScratch {
    static constexpr uint32_t MAX_INVOCATIONS = 1U << 20;
    static constexpr uint64_t MAX_SIZE = 256ULL << 20;

    [[nodiscard]] bool Fits(uint64_t vertices, uint64_t primitives) const noexcept {
        return vertices <= MAX_INVOCATIONS && primitives <= MAX_INVOCATIONS &&
               (vertices * vertex_stride +
                primitives * (uint64_t{vertices_per_primitive} * geometry_stride +
                              indices_per_primitive)) *
                       sizeof(uint32_t) <=
                   MAX_SIZE;
    }

    /// The counts of an indirect draw are only known on the GPU. The buffers are sized for twice
    /// the largest draw seen with known counts or requested by earlier draws; a primitive uses at
    /// least one vertex.
    [[nodiscard]] uint32_t IndirectCapacity(uint32_t current, uint64_t largest) const noexcept {
        uint32_t capacity = static_cast<uint32_t>(std::min<uint64_t>(
            std::max<uint64_t>(current, 2 * std::bit_ceil(largest)), MAX_INVOCATIONS));
        while (capacity > Shader::VTG_LOCAL_SIZE && !Fits(capacity, capacity)) {
            capacity /= 2;
        }
        return capacity;
    }

    uint32_t vertex_stride;
    uint32_t geometry_stride;
    uint32_t vertices_per_primitive;
    uint32_t indices_per_primitive;
};

using VtgDrawWords = std::array<uint32_t, Shader::VtgDrawInfo::NUM_WORDS>;

struct VtgDraw {
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_vertex;
    uint32_t base_instance;
    uint32_t first_index;
    /// Zero on a draw without indices
    uint32_t index_bytes;
    /// Bytes between the start of the bound index buffer and the one of the guest
    uint32_t index_misalignment;
};

/// Tells a stage running as compute what the draw is and where its vertex attributes are.
/// misalignments has, for each vertex stream, the bytes between the start of the bound buffer and
/// the one of the guest.
inline void DescribeVtgDraw(const IR::DrawBlocks& blocks, const VtgDraw& draw,
                            const std::array<uint32_t, IR::VertexBuffersBlock::Count>& misalignments,
                            VtgDrawWords& words) {
    namespace DrawInfo = Shader::VtgDrawInfo;
    words[DrawInfo::VERTEX_COUNT] = draw.vertex_count;
    words[DrawInfo::INSTANCE_COUNT] = draw.instance_count;
    words[DrawInfo::BASE_VERTEX] = draw.base_vertex;
    words[DrawInfo::BASE_INSTANCE] = draw.base_instance;
    words[DrawInfo::INDEX_SIZE] = draw.index_bytes;
    words[DrawInfo::INDEX_OFFSET] = draw.index_misalignment + draw.first_index * draw.index_bytes;
    words[DrawInfo::INDEX_MASK] =
        draw.index_bytes == 1 ? 0xffU : (draw.index_bytes == 2 ? 0xffffU : 0xffffffffU);
    const IR::VertexInputBlock& input = *blocks.vertex_input;
    for (size_t index = 0; index < DrawInfo::NUM_ATTRIBUTES; ++index) {
        const IR::VertexInputBlock::Attribute& attribute = input.attributes[index];
        const uint32_t stream = attribute.buffer;
        uint32_t* const attribute_words =
            &words[DrawInfo::ATTRIBUTES + index * DrawInfo::ATTRIBUTE_WORDS];
        attribute_words[DrawInfo::ATTRIBUTE_OFFSET] = misalignments[stream] + attribute.offset;
        attribute_words[DrawInfo::ATTRIBUTE_STRIDE] = blocks.vertex_buffers->buffers[stream].stride;
        attribute_words[DrawInfo::ATTRIBUTE_INSTANCED] = (input.instanced_mask >> stream) & 1;
        attribute_words[DrawInfo::ATTRIBUTE_DIVISOR] = input.divisors[stream];
    }
}

} // namespace VideoCommon
