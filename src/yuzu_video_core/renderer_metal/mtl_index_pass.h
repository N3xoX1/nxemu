// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>

#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"

namespace Metal {

class Device;
class Scheduler;


/// Where a rewritten index buffer ended up. When `valid` is false the pass could
/// not run and the draw has to be dropped, the guest's own indices would draw
/// the wrong primitives.
struct ConvertedIndices {
    MTL::Buffer* buffer{};
    uint32_t offset{};
    uint32_t num_indices{};
    bool valid{};
};

/// Indirect draw arguments rewritten so entries past the GPU-written count draw
/// nothing. `valid` is false when the patch could not run, in which case the
/// caller must fall back to a CPU-read count.
struct PatchedIndirect {
    MTL::Buffer* buffer{};
    uint32_t offset{};
    uint32_t stride{};
    bool valid{};
};

/// Parameters for GPU-side conditional rendering (mirrors MSL ConditionalDrawParams).
struct ConditionalDrawParams {
    uint64_t a_cpu_value{}; ///< The value, or what the slots add up to
    uint64_t b_cpu_value{};
    uint32_t mode{};          ///< 2 = Conditional, 3 = IfEqual, 4 = IfNotEqual
    uint32_t flags{};         ///< bit0:a_gpu bit1:a_64 bit2:b_gpu bit3:b_64 bit4:indexed
    uint32_t a_first_slot{};
    uint32_t a_slot_count{};
    uint32_t b_first_slot{};
    uint32_t b_slot_count{};
    uint32_t vis_mask{};
    uint32_t draw_count{};
    uint32_t num_instances{};
    uint32_t base_vertex{};
    uint32_t base_instance{};
    uint32_t reserved{};
};
static_assert(sizeof(ConditionalDrawParams) == 64);

/// Occlusion slots one report adds to `base` (mirrors the MSL VisibilityRange).
struct VisibilityRange {
    uint32_t first_slot{};
    uint32_t slot_count{};
    uint64_t base{};
};
static_assert(sizeof(VisibilityRange) == 16);

// Rewrites guest index buffers into something Metal can draw, on the GPU. Metal
// has no fan, quad, quad-strip, polygon or line-loop primitive and no 8-bit
// index type. The guest's indices live in GPU memory with writes possibly still
// in flight, so we cannot rewrite them on the CPU without racing.
//
// Output is always 32-bit indices with the base vertex folded in, so the draw
// itself uses a base vertex of zero.
class IndexPass : Common::NonCopyable, Common::NonMoveable {
public:
    explicit IndexPass(const Device& device, Scheduler& scheduler,
                       StagingBufferPool& staging_pool);
    ~IndexPass();

    /// Expands an indexed draw whose topology Metal cannot draw.
    /// @param num_indices Source indices the guest supplied.
    [[nodiscard]] ConvertedIndices Convert(
        Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology,
        Tegra::Engines::Maxwell3D::Regs::IndexFormat format, uint32_t num_indices, uint32_t base_vertex,
        MTL::Buffer* src, uint32_t src_offset);

    /// Widens an index buffer whose format Metal has no type for, and remaps a
    /// restart index onto the one Metal recognises.
    ///
    /// @param restart_index Index the guest treats as a strip restart. Pass
    ///        0xFFFFFFFF when there is nothing to remap.
    /// @param list_verts_per_prim Vertices per primitive when the topology is a
    ///        LIST, which Metal never restarts on. Non-zero makes the pass
    ///        collapse each primitive containing a marker onto vertex 0 instead
    ///        of remapping the marker, since a marker left in a list buffer is
    ///        fetched as a real, wildly out of bounds, vertex. Zero for strips
    ///        and fans, where Metal's own restart does the work.
    [[nodiscard]] ConvertedIndices Widen(Tegra::Engines::Maxwell3D::Regs::IndexFormat format,
                                         uint32_t num_indices, uint32_t base_vertex, MTL::Buffer* src,
                                         uint32_t src_offset, uint32_t restart_index = 0xFFFFFFFFu,
                                         uint32_t list_verts_per_prim = 0);

    /// Flattens a draw's primitives into one 32-bit index per primitive vertex,
    /// so `primitive * verts_per_prim + k` addresses vertex k of primitive p.
    /// Feeds geometry shader emulation, whose lowered kernel reads a captured
    /// buffer at exactly that stride. Runs for topologies Metal draws natively
    /// too, what matters is the order the *capture* visits vertices in and not
    /// what Metal can rasterise.
    /// @param is_indexed When false @p src is ignored and the indices are the
    ///        vertex numbers themselves, starting at @p base_vertex.
    /// @param count Indices (or vertices) the guest supplied.
    /// @return num_indices is `primitives * verts_per_prim`, invalid when the
    ///         topology has no expansion here.
    [[nodiscard]] ConvertedIndices ExpandPrimitives(
        Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology,
        Tegra::Engines::Maxwell3D::Regs::IndexFormat format, bool is_indexed, uint32_t count,
        uint32_t base_vertex, MTL::Buffer* src, uint32_t src_offset);

    /// Vertices one primitive of @p topology is assembled from, or 0 when
    /// ExpandPrimitives() cannot express it.
    [[nodiscard]] static uint32_t VerticesPerPrimitive(
        Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology);

    /// Primitives @p count indices of @p topology assemble into.
    [[nodiscard]] static uint32_t PrimitiveCount(
        Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology, uint32_t count);

    /// Converts a transform-feedback byte count into indirect draw arguments,
    /// Vulkan's DrawIndirectByteCountEXT which Metal has no equivalent of. The
    /// count is GPU-written, so a one-thread kernel divides it by the vertex
    /// stride and writes MTLDrawPrimitivesIndirectArguments. Reading it on the
    /// CPU would be a frame stale.
    [[nodiscard]] PatchedIndirect MakeByteCountDrawArgs(MTL::Buffer* count_buffer,
                                                        uint32_t count_offset, uint32_t stride);

    /// Emulates DrawIndirectCount by rewriting the argument entries. Metal
    /// encodes one command per indirect entry and cannot take a count buffer, so
    /// every allowed entry is encoded and the surplus ones are zeroed to draw
    /// nothing. Copied into scratch instead of patched in place, so the guest's
    /// buffer survives for later frames.
    [[nodiscard]] PatchedIndirect PatchIndirectCount(MTL::Buffer* src, uint32_t src_offset, uint32_t stride,
                                                     uint32_t max_entries, MTL::Buffer* count_buffer,
                                                     uint32_t count_offset, bool is_indexed,
                                                     bool use_upload_compute = false);

    /// Writes @p value into every 32-bit word of a buffer range. A blit encoder
    /// can only fill a *byte* pattern, so a value whose four bytes differ cannot
    /// be expressed that way.
    void Fill(MTL::Buffer* dst, uint32_t offset, uint32_t num_words, uint32_t value);

    /// Prepares a single non-indexed indirect draw whose vertex and geometry
    /// stages run as compute (mirrors vulkan_vtg_indirect.comp). Returns a
    /// buffer holding 11 uint32_t words: vertex dispatch (0..2), geometry dispatch
    /// (3..5), and MTLDrawIndexedPrimitivesIndirectArguments (6..10).
    [[nodiscard]] PatchedIndirect PrepareVtgIndirect(MTL::Buffer* args_buffer, uint32_t args_offset,
                                                     MTL::Buffer* info_buffer, uint32_t info_offset,
                                                     MTL::Buffer* feedback_buffer,
                                                     uint32_t feedback_offset, uint32_t topology,
                                                     uint32_t capacity, uint32_t indices_per_primitive,
                                                     uint32_t instance_mask);

    [[nodiscard]] bool HasVtgIndirect() const noexcept {
        return static_cast<bool>(vtg_indirect_state);
    }

    /// Evaluates a conditional rendering predicate (from occlusion visibility slots
    /// or directly from a GPU-modified BufferCache buffer when `flags & 32`) on the
    /// GPU (on Metal 4's upload command buffer so the active TBDR render pass stays
    /// open!) and writes MTLDraw{Indexed}PrimitivesIndirectArguments with
    /// instanceCount = 0 when the predicate is false. Caller must ensure the
    /// referenced buffer was written in a strictly earlier submission.
    [[nodiscard]] PatchedIndirect MakeConditionalDrawArgs(MTL::Buffer* visibility_buffer,
                                                          const ConditionalDrawParams& params,
                                                          uint32_t src_offset = 0);

    /// Adds the slots of each range on the GPU. Returns one 64-bit sum per range, no buffer when the
    /// pass could not run. A range past the end of the ring goes on at its start (@p slot_mask).
    [[nodiscard]] StagingBufferRef SumVisibility(MTL::Buffer* visibility_buffer,
                                                 std::span<const VisibilityRange> ranges,
                                                 uint32_t slot_mask);

    [[nodiscard]] bool HasConditionalDraw() const noexcept {
        return static_cast<bool>(conditional_draw_state);
    }

    [[nodiscard]] bool IsValid() const noexcept {
        return static_cast<bool>(pipeline_state);
    }

private:
    /// Kernel mode. Must match the switch in the MSL.
    enum class Mode : uint32_t {
        Quads = 0,
        QuadStrip = 1,
        Fan = 2,
        LineLoop = 3,
        Widen = 4,
        Fill = 5,
        Expand = 6,
    };

    /// How ExpandPrimitives() walks the source for one primitive. Must match the
    /// switch in the MSL.
    enum class ExpandMode : uint32_t {
        /// Independent primitives: vertex k of primitive p is at p * V + k.
        List = 0,
        /// A strip: consecutive primitives overlap all but one vertex.
        Strip = 1,
        /// A fan: every primitive shares vertex 0.
        Fan = 2,
        /// A triangle strip, whose odd primitives swap their first two vertices
        /// so the winding survives being expanded into independent triangles.
        TriangleStrip = 3,
    };

    [[nodiscard]] ConvertedIndices Run(Mode mode, uint32_t index_size, uint32_t num_source, uint32_t num_output,
                                       uint32_t num_threads, uint32_t base_vertex, MTL::Buffer* src,
                                       uint32_t src_offset, uint32_t value = 0xFFFFFFFFu,
                                       uint32_t verts_per_prim = 0, uint32_t expand_mode = 0);

    const Device& device;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;

    Owned<MTL::Library> library;
    Owned<MTL::ComputePipelineState> pipeline_state;
    /// See PatchIndirectCount.
    Owned<MTL::ComputePipelineState> indirect_patch_state;
    /// See MakeByteCountDrawArgs.
    Owned<MTL::ComputePipelineState> byte_count_state;
    /// See PrepareVtgIndirect.
    Owned<MTL::ComputePipelineState> vtg_indirect_state;
    /// See MakeConditionalDrawArgs.
    Owned<MTL::ComputePipelineState> conditional_draw_state;

    /// See SumVisibility.
    Owned<MTL::ComputePipelineState> sum_visibility_state;

    static constexpr uint32_t CONDITIONAL_ARENA_SIZE = 64 * 1024;
    static constexpr uint32_t CONDITIONAL_ENTRY_STRIDE = 32;
    static constexpr uint32_t INDIRECT_ARENA_SIZE = 64 * 1024;
    struct ScratchArena {
        MTL::Buffer* buffer{};
        uint32_t base{};
        uint32_t used{};
        uint32_t capacity{};
        uint64_t tick{};
    };
    ScratchArena conditional_arena;
    ScratchArena indirect_arena;
};

} // namespace Metal
