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

/// Memory layout of a surface in guest memory
struct SurfaceLayout {
    std::uint8_t pitch_linear; ///< 1: pitch linear, 0: block linear
    std::uint8_t block_width;  ///< log2 of the block size in GOBs
    std::uint8_t block_height;
    std::uint8_t block_depth;
};

struct TargetsBlock {
    struct Surface {
        GpuAddress address; ///< 0: no target in this slot
        VideoCore::Surface::PixelFormat format;
        std::uint32_t width; ///< in texels
        std::uint32_t height;
        std::uint32_t pitch;  ///< bytes per row of a pitch linear surface, else 0
        std::uint32_t layers; ///< array size, or depth of a 3D target
        std::uint32_t base_layer;
        std::uint32_t layer_stride; ///< bytes between layers, 0 when unknown
        SurfaceLayout layout;
        std::uint8_t volume;  ///< guest volume bit of a color target
        std::uint8_t three_d; ///< the layers are the slices of one 3D surface
        std::uint8_t pad[2];
    };
    static constexpr std::size_t MaxColors = 8;

    /// Color targets by guest slot. Slots at or past color_count are zero.
    std::array<Surface, MaxColors> colors;
    Surface depth; ///< zero when there is no depth/stencil target
    /// Slot that shader output i writes
    std::array<std::uint8_t, MaxColors> output_slots;
    std::uint32_t color_count;
    std::uint32_t samples_mode; ///< Tegra::Texture::MsaaMode of the targets
    /// Tegra::Texture::MsaaMode of the depth target: the raster sample count when target
    /// independent rasterization renders single-sample color with multisampled depth
    std::uint32_t depth_samples_mode;
    std::uint32_t clip_width; ///< render area
    std::uint32_t clip_height;
};

struct ViewportsBlock {
    static constexpr std::size_t Count = 16;
    struct Viewport {
        float scale[3];
        float translate[3];
        float depth_near;
        float depth_far;
        std::array<ViewportSwizzle, 4> swizzle;
    };
    struct Scissor {
        std::uint8_t enable;
        std::uint8_t pad;
        std::uint16_t min_x;
        std::uint16_t max_x;
        std::uint16_t min_y;
        std::uint16_t max_y;
        std::uint16_t pad2;
    };

    std::array<Viewport, Count> viewports;
    std::array<Scissor, Count> scissors;
    std::uint8_t origin_lower_left;
    std::uint8_t depth_minus_one_to_one;
    std::uint8_t transform_enabled; ///< 0: the viewport transform is bypassed
    std::uint8_t pad;
    /// Render area in guest pixels: the viewport and scissor when the transform is bypassed, and
    /// the height lower-left origins flip around
    std::uint32_t clip_x;
    std::uint32_t clip_y;
    std::uint32_t clip_width;
    std::uint32_t clip_height;
};

struct VertexBuffersBlock {
    static constexpr std::size_t Count = 32;
    struct Buffer {
        GpuAddress address; ///< 0 when the stream is disabled
        GpuAddress limit;   ///< last valid byte, 0 when the stream is disabled
        std::uint32_t stride; ///< also set on a disabled stream: the input layout keeps it
        std::uint32_t divisor; ///< 0: per vertex; else per instance, step rate
    };
    std::array<Buffer, Count> buffers;
};

struct ProgramsBlock {
    static constexpr std::size_t Count = 6; ///< VertexA, VertexB, TessCtrl, TessEval, Geometry, Fragment
    /// Base of the code region the programs are relative to
    GpuAddress region;
    /// Start of each stage's program, 0 when the stage is off. The fragment stage is off when
    /// rasterization is disabled.
    std::array<GpuAddress, Count> programs;
    /// Bit i is set when stage i is enabled (independent of address, e.g. VertexB at 0).
    std::uint8_t enabled_mask;
    std::uint8_t pad[7];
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
