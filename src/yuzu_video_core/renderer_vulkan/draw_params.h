// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/renderer_vulkan/quad_index_table.h"

namespace Vulkan {

struct DrawParams {
    uint32_t base_instance;
    uint32_t num_instances;
    uint32_t base_vertex;
    uint32_t num_vertices;
    uint32_t first_index;
    bool is_indexed;
};

[[nodiscard]] inline DrawParams MakeDrawParams(const VideoCommon::IR::DrawArgs& args) noexcept {
    DrawParams params{
        .base_instance = args.base_instance,
        .num_instances = args.instance_count,
        .base_vertex = args.indexed != 0 ? static_cast<uint32_t>(args.base_vertex) : args.first,
        .num_vertices = args.count,
        .first_index = args.indexed != 0 ? args.first : 0,
        .is_indexed = args.indexed != 0,
    };
    // Quads have 6 generated indices each, which begin at the first index or vertex of the draw.
    // See BindQuadIndexBuffer and QuadIndexedPass.
    const bool is_strip = args.topology == VideoCommon::IR::Topology::QuadStrip;
    if (is_strip || args.topology == VideoCommon::IR::Topology::Quads) {
        params.num_vertices = QuadCount(params.num_vertices, is_strip) * 6;
        params.first_index = 0;
        if (!params.is_indexed) {
            params.base_vertex = 0;
        }
        params.is_indexed = true;
    }
    return params;
}

} // namespace Vulkan
