// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>

#include "yuzu_video_core/renderer_metal/ir_to_mtl.h"
#include "yuzu_video_core/renderer_metal/mtl_buffer_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"

namespace Metal {
namespace {

ScissorBounds ScaleBounds(float left, float top, float right, float bottom, float scale, int64_t area_width,
                          int64_t area_height) {
    ScissorBounds bounds;
    bounds.left = std::clamp<int64_t>(static_cast<int64_t>(left * scale), 0, area_width);
    bounds.top = std::clamp<int64_t>(static_cast<int64_t>(top * scale), 0, area_height);
    bounds.right = std::clamp<int64_t>(static_cast<int64_t>(right * scale), bounds.left, area_width);
    bounds.bottom = std::clamp<int64_t>(static_cast<int64_t>(bottom * scale), bounds.top, area_height);
    return bounds;
}

ScissorBounds DrawBounds(const IR::ViewportsBlock& block, size_t index, float scale, int64_t area_width,
                         int64_t area_height) {
    if (block.whole_render_area == 0) {
        return GuestScissor(block, index, scale, area_width, area_height);
    }
    const IR::ViewportsBlock::Viewport& area = block.viewports[0];
    const float left = area.x;
    const float top = std::min(area.y, area.y + area.height);
    return ScaleBounds(left, top, left + std::max(area.width, 1.0f),
                       top + std::max(std::abs(area.height), 1.0f), scale, area_width, area_height);
}

MTL::Viewport ToHostViewport(const IR::ViewportsBlock& block, size_t index, float scale,
                             float depth_offset) {
    const IR::ViewportsBlock::Viewport& src = block.viewports[index];
    MTL::Viewport viewport;
    double y = src.y * scale;
    double height = src.height * scale;
    viewport.originX = src.x * scale;
    viewport.width = src.width * scale;
    viewport.znear = src.min_depth;
    viewport.zfar = src.max_depth;
    if (block.whole_render_area != 0) {
        viewport.width = std::max(viewport.width, static_cast<double>(scale));
        if (src.height == 0.0f) {
            height = scale;
        }
    } else {
        if (src.swizzle[1] == IR::ViewportSwizzle::NegativeY) {
            y += height;
            height = -height;
        }
        viewport.znear = std::clamp(src.min_depth + depth_offset, 0.0f, 1.0f);
        viewport.zfar = std::clamp(src.max_depth + depth_offset, 0.0f, 1.0f);
    }
    // Clip space y goes up in Metal, and down in the block
    viewport.originY = y + height;
    viewport.height = -height;
    if (viewport.width < 0.0) {
        viewport.originX += viewport.width;
        viewport.width = -viewport.width;
    }
    return viewport;
}

/// Is viewport `index` of the block, with its scissor, the first one again
bool RepeatsFirst(const IR::ViewportsBlock& block, size_t index) {
    return std::memcmp(&block.viewports[index], &block.viewports[0], sizeof(block.viewports[0])) ==
               0 &&
           std::memcmp(&block.scissors[index], &block.scissors[0], sizeof(block.scissors[0])) ==
               0 &&
           (block.scissor_mask >> index & 1) == (block.scissor_mask & 1);
}

} // Anonymous namespace

ScissorBounds GuestScissor(const IR::ViewportsBlock& block, size_t index, float scale, int64_t area_width,
                           int64_t area_height) {
    if ((block.scissor_mask >> index & 1) == 0) {
        return {0, 0, area_width, area_height};
    }
    const IR::ViewportsBlock::Scissor& scissor = block.scissors[index];
    return ScaleBounds(static_cast<float>(scissor.min_x), static_cast<float>(scissor.min_y),
                       static_cast<float>(scissor.max_x), static_cast<float>(scissor.max_y), scale,
                       area_width, area_height);
}

IR::Topology GeometryTopology(Shader::OutputTopology topology) {
    switch (topology) {
    case Shader::OutputTopology::PointList:
        return IR::Topology::Points;
    case Shader::OutputTopology::LineStrip:
        return IR::Topology::LineStrip;
    case Shader::OutputTopology::TriangleStrip:
        break;
    }
    return IR::Topology::TriangleStrip;
}

DrawParams MakeDrawParams(const IR::DrawArgs& args, uint32_t num_instances) {
    const bool is_indexed = args.indexed != 0;
    DrawParams params{
        .base_instance = args.base_instance,
        .num_instances = num_instances,
        .base_vertex = is_indexed ? static_cast<uint32_t>(args.base_vertex) : args.first,
        .num_vertices = args.count,
        .first_index = is_indexed ? args.first : 0,
        .is_indexed = is_indexed,
    };

    // An expanded topology becomes indexed, and `first` is folded into the
    // generated indices, which is why the base vertex drops to zero.
    const Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology =
        GuestTopology(args.topology);
    if (!is_indexed && NeedsIndexConversion(topology)) {
        params.num_vertices = ConvertedIndexCount(topology, params.num_vertices);
        params.base_vertex = 0;
        params.first_index = 0;
        params.is_indexed = true;
    }
    return params;
}

bool ViewportList::SameAs(const ViewportList& other) const noexcept {
    return count == other.count &&
           std::memcmp(viewports.data(), other.viewports.data(), count * sizeof(MTL::Viewport)) ==
               0 &&
           std::memcmp(scissors.data(), other.scissors.data(), count * sizeof(MTL::ScissorRect)) ==
               0;
}

ViewportList MakeViewports(const IR::ViewportsBlock& block, const ViewportTarget& target) {
    ViewportList list;
    list.count = 1;
    for (size_t index = 0; index < ViewportList::MAX; ++index) {
        if (index > 0 && RepeatsFirst(block, index)) {
            list.viewports[index] = list.viewports[0];
            list.scissors[index] = list.scissors[0];
            continue;
        }
        if (index > 0) {
            list.count = static_cast<uint32_t>(ViewportList::MAX);
        }
        const MTL::ScissorRect scissor =
            DrawScissor(block, index, target.scale, target.width, target.height);
        list.viewports[index] = ToHostViewport(block, index, target.scale, target.depth_offset);
        list.scissors[index] = scissor;
        list.any_scissor |= scissor.width != 0 && scissor.height != 0;
    }
    return list;
}

ViewportCache::Result ViewportCache::Next(const IR::ViewportsBlock& block,
                                          const ViewportTarget& target, bool guest_changed,
                                          bool only_vertex_writes) {
    const bool rebuild = guest_changed || !has_built || built_target != target;
    if (rebuild) {
        built = MakeViewports(block, target);
        built_target = target;
        has_built = true;
    }
    const bool fallback = !built.any_scissor;
    if (fallback && !only_vertex_writes) {
        return Result::Skip;
    }
    // A skipped draw records nothing, so the fallback is compared too: a draw that only writes
    // from its vertex stage after one would otherwise keep a scissor made for another target
    if (!rebuild && has_recorded && fallback == recorded_fallback) {
        return Result::Same;
    }
    ViewportList list = built;
    if (fallback) {
        list.scissors[0] = MTL::ScissorRect{0, 0, 1, 1};
        list.count = 1;
    }
    recorded_fallback = fallback;
    if (has_recorded && list.SameAs(recorded)) {
        return Result::Same;
    }
    recorded = list;
    has_recorded = true;
    return Result::Changed;
}

MTL::ScissorRect DrawScissor(const IR::ViewportsBlock& block, size_t index, float scale,
                             int64_t area_width, int64_t area_height) {
    const ScissorBounds bounds = DrawBounds(block, index, scale, area_width, area_height);
    return MTL::ScissorRect{
        .x = static_cast<NS::UInteger>(bounds.left),
        .y = static_cast<NS::UInteger>(bounds.top),
        .width = static_cast<NS::UInteger>(bounds.right - bounds.left),
        .height = static_cast<NS::UInteger>(bounds.bottom - bounds.top),
    };
}

DepthStencilState MakeDepthStencilState(const IR::DepthStencilBlock& block, bool has_depth,
                                        bool has_stencil) {
    DepthStencilState state{};
    // Gated on the attachment existing, since Metal (unlike Vulkan) tests a
    // stencil-enabled state against undefined contents when there is no stencil
    // attachment and kills every fragment. And gated on the *test*, not the
    // write flag: Metal has no test-enable, so Always+write really writes and
    // every test-off/write-on fullscreen quad becomes a depth eraser.
    const bool tests_depth = has_depth && block.depth_test != 0;
    state.depth_write = tests_depth && block.depth_write != 0;
    state.depth_compare =
        tests_depth ? IrToMTL::CompareOp(block.depth_compare) : MTL::CompareFunctionAlways;

    state.stencil_enable = has_stencil && block.stencil_test != 0;
    if (state.stencil_enable) {
        const auto face = [](const IR::DepthStencilBlock::Face& src) {
            return DepthStencilState::StencilFace{
                .compare = IrToMTL::CompareOp(src.compare),
                .fail = IrToMTL::StencilOp(src.fail),
                .depth_fail = IrToMTL::StencilOp(src.depth_fail),
                .pass = IrToMTL::StencilOp(src.pass),
                .read_mask = src.compare_mask,
                .write_mask = src.write_mask,
            };
        };
        state.front = face(block.front);
        state.back = face(block.back);
    }
    return state;
}

RasterState MakeRasterState(const IR::RasterBlock& block) {
    return RasterState{
        .cull_mode = IrToMTL::CullMode(block),
        .winding = IrToMTL::FrontFace(block.front_face),
        .depth_clip = block.depth_clamp != 0 ? MTL::DepthClipModeClamp : MTL::DepthClipModeClip,
        // Metal has no point-fill mode, so points fall back to lines.
        .fill_mode = block.polygon_mode == IR::PolygonMode::Fill ? MTL::TriangleFillModeFill
                                                                 : MTL::TriangleFillModeLines,
    };
}

DynamicState MakeDynamicState(const IR::RasterBlock& raster,
                              const IR::DepthStencilBlock& depth_stencil,
                              const IR::BlendBlock& blend, IR::Topology topology) {
    DynamicState state{
        .stencil_front = depth_stencil.front.reference,
        .stencil_back = depth_stencil.back.reference,
        .depth_bias = {},
        // Kept out of the pipeline key, Metal takes the blend constant per encoder.
        // It still has to be set, or Constant* blend factors multiply by Metal's
        // default of zero.
        .blend_color = blend.constants,
    };
    // The bias of the primitive Metal rasterizes: without a geometry stage, adjacency topologies
    // are drawn as triangles
    bool has_bias = false;
    switch (IrToMTL::TopologyClass(topology)) {
    case MTL::PrimitiveTopologyClassPoint:
        has_bias = raster.depth_bias_points != 0;
        break;
    case MTL::PrimitiveTopologyClassLine:
        has_bias = raster.depth_bias_lines != 0;
        break;
    default:
        has_bias = raster.depth_bias_polygons != 0;
        break;
    }
    if (has_bias) {
        state.depth_bias = {raster.depth_bias_constant, raster.depth_bias_slope,
                            raster.depth_bias_clamp};
    }
    return state;
}

} // namespace Metal
