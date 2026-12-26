// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// State of a draw as Metal takes it, from its GPU IR blocks. Nothing here needs a GPU.

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>

#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/renderer_metal/fixed_pipeline_state.h"

namespace Metal {

namespace IR = VideoCommon::IR;

/// Counts the draws lost at this point and says so each time the count doubles
#define DROP_DRAW(why)                                                                             \
    do {                                                                                           \
        static std::atomic<uint64_t> drop_count{0};                                                     \
        const uint64_t drawdiag_c = drop_count.fetch_add(1, std::memory_order_relaxed) + 1;             \
        if (std::has_single_bit(drawdiag_c)) {                                                     \
            LOG_WARNING(Render_Metal, "Dropped {} draw(s): {}", drawdiag_c, why);                  \
        }                                                                                          \
    } while (0)

/// Flags of this backend, after the ones all the backends have
namespace Dirty {
enum : uint8_t {
    PipelineState = VideoCommon::Dirty::LastCommonEntry, ///< what BuildFixedPipelineState reads
    Viewports,                                           ///< and scissors
    XfbSession,
};
} // namespace Dirty

/// The shared buffer cache and its runtimes name topologies as the guest does, with the same
/// numbers
[[nodiscard]] inline Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology
GuestTopology(IR::Topology topology) {
    return static_cast<Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology>(topology);
}

/// What a geometry stage sends to the rasterizer
[[nodiscard]] IR::Topology GeometryTopology(Shader::OutputTopology topology);

/// The arguments of a draw for Metal, which only draws some topologies
struct DrawParams {
    uint32_t base_instance{};
    uint32_t num_instances{};
    uint32_t base_vertex{};
    uint32_t num_vertices{};
    uint32_t first_index{};
    bool is_indexed{};

    [[nodiscard]] bool operator==(const DrawParams&) const noexcept = default;
};

[[nodiscard]] DrawParams MakeDrawParams(const IR::DrawArgs& args, uint32_t num_instances);

/// Viewports and scissors in host pixels
struct ViewportList {
    static constexpr size_t MAX = IR::ViewportsBlock::Count;

    std::array<MTL::Viewport, MAX> viewports; ///< not set by the constructor
    std::array<MTL::ScissorRect, MAX> scissors;
    /// 1 when they are all the same: the driver validates every one that is bound
    uint32_t count{};
    bool any_scissor{}; ///< does one of the scissors let something through

    /// Is it what the encoder would get from `other`
    [[nodiscard]] bool SameAs(const ViewportList& other) const noexcept;
};

/// What the viewports depend on besides their block
struct ViewportTarget {
    int64_t width{}; ///< of the render area, in host pixels
    int64_t height{};
    float scale{1.0f};
    float depth_offset{}; ///< see IR::D24CompareOffset

    [[nodiscard]] bool operator==(const ViewportTarget&) const noexcept = default;
};

[[nodiscard]] ViewportList MakeViewports(const IR::ViewportsBlock& block,
                                         const ViewportTarget& target);

/// The viewports the encoder was last given, so that a draw only sends them when they change
class ViewportCache {
public:
    enum class Result : uint8_t {
        Same,    ///< the encoder already has them
        Changed, ///< Recorded() has to be sent
        Skip,    ///< every scissor is empty, and Metal rejects an empty rectangle
    };

    /// @param guest_changed The block may differ from the previous one
    /// @param only_vertex_writes Nothing is rasterized, but the vertex stage has to run: an empty
    ///                           scissor becomes a 1x1 one
    [[nodiscard]] Result Next(const IR::ViewportsBlock& block, const ViewportTarget& target,
                              bool guest_changed, bool only_vertex_writes);

    [[nodiscard]] const ViewportList& Recorded() const noexcept {
        return recorded;
    }
    [[nodiscard]] const ViewportTarget& Target() const noexcept {
        return built_target;
    }

private:
    ViewportList built{}; ///< from the last block, without the 1x1 scissor
    ViewportList recorded{};
    ViewportTarget built_target{};
    bool has_built{};
    bool has_recorded{};
    bool recorded_fallback{}; ///< is `recorded` the 1x1 scissor
};

/// A rectangle in host pixels, inside the render area
struct ScissorBounds {
    int64_t left;
    int64_t top;
    int64_t right;
    int64_t bottom;
};

/// Scissor `index` alone, which is also what cuts a clear
[[nodiscard]] ScissorBounds GuestScissor(const IR::ViewportsBlock& block, size_t index, float scale,
                                         int64_t area_width, int64_t area_height);

/// What cuts the draws to viewport `index`: the render area replaces the scissors when shaders
/// output pixels
[[nodiscard]] MTL::ScissorRect DrawScissor(const IR::ViewportsBlock& block, size_t index, float scale,
                                           int64_t area_width, int64_t area_height);

/// Kept out of the pipeline key: a depth function change is not a recompile.
[[nodiscard]] DepthStencilState MakeDepthStencilState(const IR::DepthStencilBlock& block,
                                                      bool has_depth, bool has_stencil);

/// Rasterizer state Metal sets on the encoder
struct RasterState {
    MTL::CullMode cull_mode{MTL::CullModeNone};
    MTL::Winding winding{MTL::WindingClockwise};
    MTL::DepthClipMode depth_clip{MTL::DepthClipModeClip};
    MTL::TriangleFillMode fill_mode{MTL::TriangleFillModeFill};

    [[nodiscard]] bool operator==(const RasterState&) const noexcept = default;
};

[[nodiscard]] RasterState MakeRasterState(const IR::RasterBlock& block);

/// Values that change more often than the state around them
struct DynamicState {
    uint32_t stencil_front{};
    uint32_t stencil_back{};
    std::array<float, 3> depth_bias{}; ///< units, slope and clamp
    std::array<float, 4> blend_color{};

    [[nodiscard]] bool operator==(const DynamicState&) const noexcept = default;
};

/// @param topology What reaches the rasterizer: the one of the geometry stage if it runs
[[nodiscard]] DynamicState MakeDynamicState(const IR::RasterBlock& raster,
                                            const IR::DepthStencilBlock& depth_stencil,
                                            const IR::BlendBlock& blend, IR::Topology topology);

} // namespace Metal
