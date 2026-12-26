// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/engines/maxwell_3d.h"

#include <memory>

namespace VideoCore {
class RasterizerInterface;
}

namespace VideoCommon::IR {
class MaxwellFrontend;
}

namespace Tegra::Engines {
using PrimitiveTopologyControl = Maxwell3D::Regs::PrimitiveTopologyControl;
using PrimitiveTopology = Maxwell3D::Regs::PrimitiveTopology;
using PrimitiveTopologyOverride = Maxwell3D::Regs::PrimitiveTopologyOverride;
using IndexBuffer = Maxwell3D::Regs::IndexBuffer;
using VertexBuffer = Maxwell3D::Regs::VertexBuffer;
using IndexBufferSmall = Maxwell3D::Regs::IndexBufferSmall;

class DrawManager {
public:
    enum class DrawMode : uint32_t { General = 0, Instance, InlineIndex };
    struct State {
        PrimitiveTopology topology{};
        DrawMode draw_mode{};
        bool draw_indexed{};
        uint32_t base_index{};
        VertexBuffer vertex_buffer;
        IndexBuffer index_buffer;
        uint32_t base_instance{};
        uint32_t instance_count{};
        std::vector<uint8_t> inline_index_draw_indexes;
    };

    struct IndirectParams {
        bool is_byte_count;
        bool is_indexed;
        bool include_count;
        GPUVAddr count_start_address;
        GPUVAddr indirect_start_address;
        size_t buffer_size;
        size_t max_draw_counts;
        size_t stride;
        /// Mask the macro applies to the instance count it reads from memory. Only draws whose
        /// vertex and geometry stages run as compute apply it to arguments on the GPU.
        uint32_t instance_mask{0xFFFFFFFF};
    };

    explicit DrawManager(Maxwell3D* maxwell_3d);
    ~DrawManager();

    void ProcessMethodCall(uint32_t method, uint32_t argument);

    /// GPU thread side of the GPU IR
    VideoCommon::IR::MaxwellFrontend& IrFrontend() const {
        return *ir_frontend;
    }

    void Clear(uint32_t layer_count);

    void DrawDeferred();

    void DrawArray(PrimitiveTopology topology, uint32_t vertex_first, uint32_t vertex_count,
                   uint32_t base_instance, uint32_t num_instances);
    void DrawArrayInstanced(PrimitiveTopology topology, uint32_t vertex_first, uint32_t vertex_count,
                            bool subsequent);

    void DrawIndex(PrimitiveTopology topology, uint32_t index_first, uint32_t index_count, uint32_t base_index,
                   uint32_t base_instance, uint32_t num_instances);

    /// Indirect draws return false when the host needs their parameters on the CPU
    bool DrawArrayIndirect(PrimitiveTopology topology);

    bool DrawIndexedIndirect(PrimitiveTopology topology, uint32_t index_first, uint32_t index_count);

    const State& GetDrawState() const {
        return draw_state;
    }

    IndirectParams& GetIndirectParams() {
        return indirect_state;
    }

    const IndirectParams& GetIndirectParams() const {
        return indirect_state;
    }

private:
    void SetInlineIndexBuffer(uint32_t index);

    void DrawBegin();

    void DrawEnd(uint32_t instance_count = 1, bool force_draw = false);

    void DrawIndexSmall(uint32_t argument);

    void DrawTexture();

    /// The rasterizer is about to use the state without a draw

    void UpdateTopology();

    void ProcessDraw(bool draw_indexed, uint32_t instance_count);

    bool ProcessDrawIndirect();

    Maxwell3D* maxwell3d{};
    State draw_state{};
    IndirectParams indirect_state{};
    std::unique_ptr<VideoCommon::IR::MaxwellFrontend> ir_frontend;
};
} // namespace Tegra::Engines
