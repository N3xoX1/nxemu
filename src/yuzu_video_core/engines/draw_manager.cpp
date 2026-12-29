// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"

namespace Tegra::Engines {
using VideoCommon::IR::DrawArgs;

DrawManager::DrawManager(Maxwell3D& maxwell3d_) : maxwell3d(maxwell3d_) {}

void DrawManager::ProcessMethodCall(uint32_t method, uint32_t argument) {
    const Maxwell3D::Regs& regs{maxwell3d.front_regs};
    switch (method) {
    case MAXWELL3D_REG_INDEX(clear_surface):
        return Clear(1);
    case MAXWELL3D_REG_INDEX(draw.begin):
        return DrawBegin();
    case MAXWELL3D_REG_INDEX(draw.end):
        return DrawEnd();
    case MAXWELL3D_REG_INDEX(index_buffer.count):
        draw_indexed = true;
        break;
    case MAXWELL3D_REG_INDEX(index_buffer32_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer16_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer8_subsequent):
        instance_count++;
        [[fallthrough]];
    case MAXWELL3D_REG_INDEX(index_buffer32_first):
    case MAXWELL3D_REG_INDEX(index_buffer16_first):
    case MAXWELL3D_REG_INDEX(index_buffer8_first):
        return DrawIndexSmall(argument);
    case MAXWELL3D_REG_INDEX(draw_inline_index):
        inline_indices.push_back(argument);
        draw_mode = DrawMode::InlineIndex;
        break;
    case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
        inline_indices.insert(inline_indices.end(),
                              {regs.inline_index_2x16.even, regs.inline_index_2x16.odd});
        draw_mode = DrawMode::InlineIndex;
        break;
    case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
        inline_indices.insert(inline_indices.end(),
                              {regs.inline_index_4x8.index0, regs.inline_index_4x8.index1,
                               regs.inline_index_4x8.index2, regs.inline_index_4x8.index3});
        draw_mode = DrawMode::InlineIndex;
        break;
    case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
        DrawArrayInstanced(regs.vertex_array_instance_first.topology.Value(),
                           regs.vertex_array_instance_first.start.Value(),
                           regs.vertex_array_instance_first.count.Value(), false);
        break;
    case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
        DrawArrayInstanced(regs.vertex_array_instance_subsequent.topology.Value(),
                           regs.vertex_array_instance_subsequent.start.Value(),
                           regs.vertex_array_instance_subsequent.count.Value(), true);
        break;
    case MAXWELL3D_REG_INDEX(draw_texture.src_y0):
        maxwell3d.FrontDrawTexture();
        break;
    default:
        break;
    }
}

void DrawManager::Clear(uint32_t layer_count) {
    // The clear must not erase before them what the pending instances draw
    DrawDeferred();
    maxwell3d.FrontClear(layer_count);
}

void DrawManager::DrawDeferred() {
    if (draw_mode != DrawMode::Instance || instance_count == 0) {
        return;
    }
    DrawEnd(instance_count + 1, true);
    instance_count = 0;
}

void DrawManager::DrawArrayInstanced(PrimitiveTopology draw_topology, uint32_t first, uint32_t count,
                                     bool subsequent) {
    topology = draw_topology;
    if (!subsequent) {
        instance_count = 1;
    }
    const uint32_t base_instance = instance_count - 1;
    // Each method draws its instance here; the count only numbers the next one. Staying in the
    // Instance mode would have the next draw.begin, or a method that ends an instance loop, draw
    // the array again through DrawDeferred.
    draw_mode = DrawMode::General;
    instance_count++;
    maxwell3d.FrontDraw(
        VideoCommon::IR::LowerArrayDraw(Topology(topology), first, count, base_instance, 1));
}

void DrawManager::DrawBegin() {
    const Maxwell3D::Regs& regs{maxwell3d.front_regs};
    if (regs.draw.instance_id == Maxwell3D::Regs::Draw::InstanceId::First) {
        DrawDeferred();
        instance_count = 0;
        draw_mode = DrawMode::General;
    } else if (regs.draw.instance_id == Maxwell3D::Regs::Draw::InstanceId::Subsequent) {
        instance_count++;
        draw_mode = DrawMode::Instance;
    }
    topology = regs.draw.topology;
}

void DrawManager::DrawEnd(uint32_t instances, bool force_draw) {
    const Maxwell3D::Regs& regs{maxwell3d.front_regs};
    switch (draw_mode) {
    case DrawMode::Instance:
        if (!force_draw) {
            break;
        }
        [[fallthrough]];
    case DrawMode::General:
        if (draw_indexed) {
            DrawIndexed(topology, regs.index_buffer.first, regs.index_buffer.count, instances);
        } else {
            maxwell3d.FrontDraw(VideoCommon::IR::LowerArrayDraw(
                Topology(topology), regs.vertex_buffer.first, regs.vertex_buffer.count,
                regs.global_base_instance_index, instances));
        }
        draw_indexed = false;
        break;
    case DrawMode::InlineIndex: {
        // The first index of the registers is one of the buffer in memory, not of the inline indices
        DrawArgs args = VideoCommon::IR::LowerIndexedDraw(
            Topology(topology), regs.index_buffer, 0,
            static_cast<uint32_t>(inline_indices.size()), regs.global_base_vertex_index,
            regs.global_base_instance_index, instances);
        args.index_format = VideoCommon::IR::IndexFormat::U32;
        if (!inline_indices.empty()) {
            args.index_address = 0;
            args.index_limit = 0;
        }
        maxwell3d.FrontDraw(args, inline_indices);
        inline_indices.clear();
        // The next draw may keep the instance id, which leaves the mode as it is
        draw_mode = DrawMode::General;
        draw_indexed = false;
        break;
    }
    }
}

void DrawManager::DrawIndexSmall(uint32_t argument) {
    const Maxwell3D::Regs::IndexBufferSmall small{argument};
    topology = small.topology;
    DrawIndexed(topology, small.first, small.count, 1);
}

void DrawManager::DrawIndexed(PrimitiveTopology draw_topology, uint32_t first, uint32_t count,
                              uint32_t instances) {
    const Maxwell3D::Regs& regs{maxwell3d.front_regs};
    maxwell3d.FrontDraw(VideoCommon::IR::LowerIndexedDraw(
        Topology(draw_topology), regs.index_buffer, first, count, regs.global_base_vertex_index,
        regs.global_base_instance_index, instances));
}

DrawManager::PrimitiveTopology DrawManager::Topology(PrimitiveTopology draw_topology) const {
    return VideoCommon::IR::TopologyOverride(maxwell3d.front_regs).value_or(draw_topology);
}
} // namespace Tegra::Engines
