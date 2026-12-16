// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// GPU IR types, step 2 of docs/gpu-ir-coherence-contract.md: direct draws.
//
// Nothing here names a Maxwell register. A frontend (Maxwell, Ampere, NVN HLE) fills these
// structures; a backend reads them. Blocks are plain values: two blocks are the same state when
// their bytes are equal, so every block is zero-filled before a frontend writes it.

#include <array>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "yuzu_video_core/surface.h"

namespace VideoCommon::IR {

using GpuAddress = std::uint64_t;

/// 0 is no block. Each frontend instance (decode or GPU side, one per channel) numbers its
/// blocks in its own range, so an id names one block for the whole process: a changed block
/// always gets a new id and ids never repeat (48-bit counter per instance).
using BlockId = std::uint64_t;

enum class Topology : std::uint8_t {
    Points,
    Lines,
    LineLoop,
    LineStrip,
    Triangles,
    TriangleStrip,
    TriangleFan,
    Quads,
    QuadStrip,
    Polygon,
    LinesAdjacency,
    LineStripAdjacency,
    TrianglesAdjacency,
    TriangleStripAdjacency,
    Patches,
};

enum class IndexFormat : std::uint8_t {
    U8,
    U16,
    U32,
};

/// Swizzle of one viewport output component
enum class ViewportSwizzle : std::uint8_t {
    PositiveX,
    NegativeX,
    PositiveY,
    NegativeY,
    PositiveZ,
    NegativeZ,
    PositiveW,
    NegativeW,
};

/// How the texels of a surface are ordered in guest memory
enum class SurfaceTiling : std::uint8_t {
    Linear, ///< rows of `pitch` bytes
    Block,  ///< block linear: the block sizes say how
};

enum class SurfaceKind : std::uint8_t {
    Layered, ///< a 2D surface, or an array of them
    Volume,  ///< slices of one 3D surface
};

struct TargetsBlock {
    struct Surface {
        GpuAddress address; ///< 0: no target in this slot
        VideoCore::Surface::PixelFormat format;
        std::uint32_t width;  ///< in texels, in samples when the target is multisampled
        std::uint32_t height; ///< same
        std::uint32_t pitch;  ///< bytes per row of a linear surface, else 0
        std::uint32_t layers; ///< array layers, or slices of a volume
        std::uint32_t layer_stride; ///< bytes between layers, 0 when unknown
        SurfaceTiling tiling;
        SurfaceKind kind;
        /// Log2 of the size of a block: bytes in a row, rows and slices. 0 when linear.
        std::uint8_t block_bytes_log2;
        std::uint8_t block_rows_log2;
        std::uint8_t block_slices_log2;
        std::uint8_t pad[3];
    };
    static constexpr std::size_t MaxColors = 8;

    /// Color targets by slot, zero when the slot has none
    std::array<Surface, MaxColors> colors;
    Surface depth; ///< zero when there is no depth/stencil target
    /// Slot that shader output i writes
    std::array<std::uint8_t, MaxColors> output_slots;
    std::uint32_t color_samples; ///< samples per pixel of the color targets
    /// Samples per pixel of the depth target. More than color_samples when single-sample color
    /// is rendered with multisampled depth.
    std::uint32_t depth_samples;
    std::uint32_t render_width; ///< render area
    std::uint32_t render_height;
};

/// Rectangles in guest pixels, from the top left corner of the targets, rows going down
struct ViewportsBlock {
    static constexpr std::size_t Count = 16;
    struct Viewport {
        float x;
        float y;
        float width;
        float height; ///< negative: clip space is upside down and y is the bottom row
        float min_depth; ///< depth of clip space z = 0
        float max_depth; ///< depth of clip space z = 1
        std::array<ViewportSwizzle, 4> swizzle;
    };
    struct Scissor {
        std::int32_t min_x;
        std::int32_t min_y;
        std::int32_t max_x; ///< exclusive
        std::int32_t max_y;
    };

    std::array<Viewport, Count> viewports;
    std::array<Scissor, Count> scissors;
    /// Bit i is set when scissor i cuts. The rectangles of the others are zero.
    std::uint32_t scissor_mask;
    /// 1: shaders output pixels, not clip space, and every viewport and scissor is the whole
    /// render area. A host that scales it rounds outwards, so the area stays covered.
    std::uint32_t whole_render_area;
};

struct VertexBuffersBlock {
    static constexpr std::size_t Count = 32;
    struct Buffer {
        GpuAddress address;   ///< 0 when there is no buffer
        std::uint64_t size;   ///< bytes
        std::uint32_t stride; ///< also set without a buffer: the input layout keeps it
        std::uint32_t pad;
    };
    std::array<Buffer, Count> buffers;
};

/// Names a shader program of the frontend, 0 is no program. The same program always has the
/// same handle (see program_table.h).
using ProgramHandle = std::uint32_t;

struct ProgramsBlock {
    static constexpr std::size_t Count = 6; ///< VertexA, VertexB, TessCtrl, TessEval, Geometry, Fragment
    /// Program of each stage, 0 when the stage is off. The fragment stage is off when
    /// rasterization is disabled.
    std::array<ProgramHandle, Count> programs;
};

enum class BlockKind : std::uint8_t {
    Targets,
    Viewports,
    VertexBuffers,
    Programs,
    Count,
};
constexpr std::size_t NumBlockKinds = static_cast<std::size_t>(BlockKind::Count);

/// One bit per BlockKind
using KindMask = std::uint8_t;
constexpr KindMask AllKinds = (1U << NumBlockKinds) - 1;
constexpr KindMask KindBit(BlockKind kind) {
    return static_cast<KindMask>(1U << static_cast<unsigned>(kind));
}

/// Blocks travel as 32-bit words from the decode thread to the GPU thread
template <typename T>
inline constexpr bool IsBlock = std::is_trivially_copyable_v<T> &&
                                std::is_standard_layout_v<T> && sizeof(T) % 4 == 0;
static_assert(IsBlock<TargetsBlock> && IsBlock<ViewportsBlock> && IsBlock<VertexBuffersBlock> &&
              IsBlock<ProgramsBlock>);

// Uniform buffers are not a block: they change on most draws (76 % in TOTK, nearly every
// content new) and are bound one slot at a time, as NVN binds them. The backend keeps the
// per-slot binding table the CB bind and prefetch methods update.

/// The arguments of a direct draw
struct DrawArgs {
    GpuAddress index_address; ///< first byte of the index buffer, 0 for a non-indexed draw
    GpuAddress index_limit;   ///< last valid byte of the index buffer
    std::uint32_t first;      ///< first index, or first vertex
    std::uint32_t count;      ///< index or vertex count
    std::int32_t base_vertex;
    std::uint32_t base_instance;
    std::uint32_t instance_count;
    Topology topology;
    IndexFormat index_format;
    std::uint8_t indexed;
    std::uint8_t pad;
};

struct DrawCommand {
    std::array<BlockId, NumBlockKinds> blocks;
    DrawArgs args;
};

/// Decode thread ids are below this bit, ids of blocks the GPU thread built have it
constexpr BlockId ExecuteBuiltId = BlockId{1} << 63;

/// Ids of one frontend instance: its range in bits 48 to 62, a counter below
class BlockIds {
public:
    BlockIds();
    BlockId Next() {
        return base | ++counter;
    }

private:
    BlockId base;
    BlockId counter = 0;
};

} // namespace VideoCommon::IR
