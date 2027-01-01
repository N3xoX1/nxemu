// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// GPU IR types (docs/gpu-ir-coherence-contract.md): the state and the arguments of draws.
//
// Nothing here names a Maxwell register. A frontend (Maxwell, Ampere, NVN HLE) fills these
// structures; a backend reads them. Blocks are plain values: two blocks are the same state when
// their bytes are equal, so every block is zero-filled before a frontend writes it.

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <tuple>
#include <type_traits>

#include "yuzu_video_core/surface.h"

namespace VideoCommon::IR {

using GpuAddress = std::uint64_t;

/// 0 is no block. Each frontend instance (decode or GPU side, one per channel) numbers its
/// blocks in its own range, so an id names one block for the whole process: a changed block
/// always gets a new id and ids never repeat (48-bit counter per instance).
using BlockId = std::uint64_t;

constexpr std::size_t MaxShaderStages = 5; ///< vertex, both tessellation ones, geometry, fragment
constexpr std::size_t MaxConstantBuffers = 18; ///< per stage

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

// Pipeline caches on disk store the numbers of the enums below: never renumber them.

enum class CompareOp : std::uint8_t {
    Never,
    Less,
    Equal,
    LessEqual,
    Greater,
    NotEqual,
    GreaterEqual,
    Always,
};

enum class StencilOp : std::uint8_t {
    Keep,
    Zero,
    Replace,
    IncrementClamp,
    DecrementClamp,
    Invert,
    IncrementWrap,
    DecrementWrap,
};

enum class BlendOp : std::uint8_t {
    Add,
    Subtract,
    ReverseSubtract,
    Min,
    Max,
};

enum class BlendFactor : std::uint8_t {
    Zero,
    One,
    SrcColor,
    OneMinusSrcColor,
    SrcAlpha,
    OneMinusSrcAlpha,
    DstAlpha,
    OneMinusDstAlpha,
    DstColor,
    OneMinusDstColor,
    SrcAlphaSaturate,
    Src1Color,
    OneMinusSrc1Color,
    Src1Alpha,
    OneMinusSrc1Alpha,
    ConstantColor,
    OneMinusConstantColor,
    ConstantAlpha,
    OneMinusConstantAlpha,
};

enum class LogicOp : std::uint8_t {
    Clear,
    And,
    AndReverse,
    Copy,
    AndInverted,
    NoOp,
    Xor,
    Or,
    Nor,
    Equivalent,
    Invert,
    OrReverse,
    CopyInverted,
    OrInverted,
    Nand,
    Set,
};

enum class PolygonMode : std::uint8_t {
    Point,
    Line,
    Fill,
};

enum class CullFace : std::uint8_t {
    Front,
    Back,
    FrontAndBack,
};

enum class FrontFace : std::uint8_t {
    Clockwise,
    CounterClockwise,
};

enum class TessPrimitive : std::uint8_t {
    Isolines,
    Triangles,
    Quads,
};

enum class TessSpacing : std::uint8_t {
    Equal,
    FractionalOdd,
    FractionalEven,
};

/// Samples of a pixel and where they are. The last four have more coverage than color samples.
enum class SamplePattern : std::uint8_t {
    X1 = 0,
    X2 = 1,
    X4 = 2,
    X8 = 3,
    X8Direct3D = 4,
    X2Direct3D = 5,
    X16 = 6,
    X4Coverage8 = 8,
    X4Coverage16 = 9,
    X8Coverage16 = 10,
    X8Coverage32 = 11,
};

/// Components of a vertex attribute, from the lowest bits up
enum class VertexLayout : std::uint8_t {
    None = 0x00,
    R32G32B32A32 = 0x01,
    R32G32B32 = 0x02,
    R16G16B16A16 = 0x03,
    R32G32 = 0x04,
    R16G16B16 = 0x05,
    R8G8B8A8 = 0x0A,
    R16G16 = 0x0F,
    R32 = 0x12,
    R8G8B8 = 0x13,
    R8G8 = 0x18,
    R16 = 0x1B,
    R8 = 0x1D,
    A2B10G10R10 = 0x30,
    B10G11R11 = 0x31,
    G8R8 = 0x32,
    X8B8G8R8 = 0x33,
    A8 = 0x34,
};

[[nodiscard]] constexpr std::uint32_t VertexLayoutSizeBytes(VertexLayout layout) noexcept {
    switch (layout) {
    case VertexLayout::R32G32B32A32:
        return 16;
    case VertexLayout::R32G32B32:
        return 12;
    case VertexLayout::R16G16B16A16:
    case VertexLayout::R32G32:
        return 8;
    case VertexLayout::R16G16B16:
        return 6;
    case VertexLayout::R8G8B8A8:
    case VertexLayout::X8B8G8R8:
    case VertexLayout::R16G16:
    case VertexLayout::R32:
    case VertexLayout::A2B10G10R10:
    case VertexLayout::B10G11R11:
        return 4;
    case VertexLayout::R8G8B8:
        return 3;
    case VertexLayout::R8G8:
    case VertexLayout::G8R8:
    case VertexLayout::R16:
        return 2;
    case VertexLayout::R8:
    case VertexLayout::A8:
        return 1;
    case VertexLayout::None:
        return 0;
    }
    return 0;
}

/// How the bits of a vertex attribute become the number the shader reads
[[nodiscard]] constexpr std::uint32_t ComponentCount(VertexLayout layout) {
    switch (layout) {
    case VertexLayout::R32G32B32A32:
    case VertexLayout::R16G16B16A16:
    case VertexLayout::R8G8B8A8:
    case VertexLayout::X8B8G8R8:
    case VertexLayout::A2B10G10R10:
        return 4;
    case VertexLayout::R32G32B32:
    case VertexLayout::R16G16B16:
    case VertexLayout::R8G8B8:
    case VertexLayout::B10G11R11:
        return 3;
    case VertexLayout::R32G32:
    case VertexLayout::R16G16:
    case VertexLayout::R8G8:
    case VertexLayout::G8R8:
        return 2;
    case VertexLayout::R32:
    case VertexLayout::R16:
    case VertexLayout::R8:
    case VertexLayout::A8:
        return 1;
    case VertexLayout::None:
        break;
    }
    return 0;
}

enum class VertexNumeric : std::uint8_t {
    None,
    SNorm,
    UNorm,
    SInt,
    UInt,
    UScaled,
    SScaled,
    Float,
};

/// What the shader reads a vertex attribute as. Shaders are made for it.
enum class NumberKind : std::uint8_t {
    None, ///< no attribute
    Float,
    SInt,
    UInt,
};

constexpr NumberKind KindOfNumber(VertexNumeric numeric) {
    const bool is_integer = numeric == VertexNumeric::SInt || numeric == VertexNumeric::UInt;
    const NumberKind integer = numeric == VertexNumeric::SInt ? NumberKind::SInt : NumberKind::UInt;
    const NumberKind other = numeric == VertexNumeric::None ? NumberKind::None : NumberKind::Float;
    return is_integer ? integer : other;
}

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

/// What the queries read of transform feedback. They may run between draws, after state changes
/// that have not produced a draw block.
struct FeedbackState {
    struct Buffer {
        std::uint32_t stream;
        std::uint32_t stride;
        std::uint32_t enable;
        bool operator==(const Buffer&) const = default;
    };
    std::array<Buffer, 4> buffers;
    std::uint32_t enabled;
    /// Changes each time the guest starts or stops the capture, also between two draws
    std::uint32_t session;
    bool operator==(const FeedbackState&) const = default;
};

/// Tells whether the next draws and clears run
struct Predicate {
    enum class Mode : std::uint32_t {
        Disabled, ///< they run
        Never,
        // The ones below compare values in memory
        Conditional,
        IfEqual,
        IfNotEqual,
    };
    GpuAddress address;
    Mode mode;
    std::uint32_t pad;

    [[nodiscard]] constexpr bool ReadsMemory() const noexcept {
        return mode >= Mode::Conditional;
    }
};

struct ClearCommand {
    std::array<float, 4> color;
    float depth_value;
    std::int32_t stencil_value;
    std::uint32_t layer;
    std::uint32_t layer_count;
    std::uint32_t target;
    std::uint32_t target_count;
    std::uint32_t color_mask; ///< RGBA, low bit first
    std::uint8_t stencil_mask; ///< stencil bits that the clear writes, 0 without stencil
    bool depth;
    bool stencil;
    bool use_scissor;
    bool viewport_clip;
    bool upper_left;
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
        std::uint8_t offset_clip; ///< A shifted render area cannot describe the whole mip.
        std::uint8_t pad[2];
        std::uint32_t base_layer; ///< first layer, or slice of a volume, that draws go to
        std::uint32_t pad2;

        /// The framebuffer leaves out a slot with no address or no size: the texture cache
        /// creates no image for it. The pipeline must count the same attachments.
        [[nodiscard]] constexpr bool HasAttachment() const noexcept {
            return address != 0 && width != 0 && height != 0 &&
                   (tiling == SurfaceTiling::Linear || layers != 0);
        }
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
    /// Format each slot is declared with, Invalid when it is not. Pipelines are made for these: a
    /// slot can have a format and no target.
    std::array<VideoCore::Surface::PixelFormat, MaxColors> output_formats;
    VideoCore::Surface::PixelFormat depth_format; ///< same, Invalid without depth/stencil
    /// Bit i is set when the fourth component of output i is padding, not alpha
    std::uint32_t opaque_outputs;

    /// A single block-linear color layer can include padding up to the end of a GOB.
    /// The cache must still check the tiled footprint before sharing a physical image.
    [[nodiscard]] constexpr bool HasPaddedRow(const Surface& target,
                                              std::uint32_t texel_bytes) const noexcept {
        if (target.offset_clip || target.base_layer != 0 || target.tiling != SurfaceTiling::Block ||
            target.kind != SurfaceKind::Layered ||
            target.layers != 1 || color_samples != 1 || target.block_slices_log2 != 0 ||
            target.block_bytes_log2 != 6 || render_width == 0 || render_width >= target.width ||
            render_height == 0 || render_height != target.height || texel_bytes == 0) {
            return false;
        }
        const std::uint64_t row = std::uint64_t{render_width} * texel_bytes;
        return ((row + 63) & ~std::uint64_t{63}) == std::uint64_t{target.width} * texel_bytes;
    }

    /// Returns render_width when anchored at x == 0, or 0 (unbounded) when shifted.
    [[nodiscard]] constexpr std::uint32_t WriteBoundsWidth() const noexcept {
        for (const Surface& color : colors) {
            if (color.address != 0 && color.offset_clip != 0) {
                return 0;
            }
        }
        return render_width;
    }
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
    /// 1: shaders output pixels, not clip space, every viewport is the whole render area and
    /// draws are cut by it instead of the scissors. Clears still use the scissors. A host that
    /// scales the area rounds outwards, so it stays covered.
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

/// Place of a program in a draw. VertexA runs before VertexB, in the same stage.
enum class ProgramSlot : std::uint8_t {
    VertexA,
    VertexB,
    TessControl,
    TessEvaluation,
    Geometry,
    Fragment,
    Count,
};
constexpr std::size_t MaxPrograms = static_cast<std::size_t>(ProgramSlot::Count);

struct ProgramsBlock {
    static constexpr std::size_t Count = MaxPrograms; ///< by ProgramSlot
    /// Program of each stage, 0 when the stage is off. The fragment stage is off when
    /// rasterization is disabled.
    std::array<ProgramHandle, Count> programs;
};

/// What the covered share of a pixel multiplies, when the color has fewer samples than the raster
enum class CoverageModulation : std::uint8_t {
    None,
    Color,
    Alpha,
    ColorAndAlpha,
};

/// Primitive assembly and rasterization. Fields named as a question are 0 or 1.
struct RasterBlock {
    float line_width;
    float point_size;
    float depth_bias_constant; ///< in units of the depth format
    float depth_bias_clamp;
    float depth_bias_slope;
    std::uint32_t restart_index; ///< 0 without primitive restart
    PolygonMode polygon_mode;
    CullFace cull_face;
    std::uint8_t cull_enable;
    FrontFace front_face; ///< as seen in the targets, rows going down
    std::uint8_t depth_bias_points; ///< is the bias applied to points
    std::uint8_t depth_bias_lines;
    std::uint8_t depth_bias_polygons;
    std::uint8_t depth_clamp; ///< clamps depth instead of clipping
    std::uint8_t discard;     ///< nothing is rasterized
    std::uint8_t primitive_restart;
    std::uint8_t smooth_lines;
    std::uint8_t provoking_vertex_last;
    std::uint8_t conservative;
    std::uint8_t negative_one_to_one; ///< clip space depth goes from -1 to 1, not 0 to 1
    std::uint8_t lower_left_origin;   ///< shaders count rows from the bottom
    std::uint8_t count_samples;       ///< occlusion counter
    SamplePattern samples;            ///< of the rasterizer
    std::uint8_t resolve_color; ///< color has one sample: the draw is averaged into it
    std::uint8_t alpha_to_coverage;
    std::uint8_t alpha_to_coverage_dither; ///< over 2x2 pixels, 0 without alpha to coverage
    std::uint8_t alpha_to_one;
    TessPrimitive tess_primitive;
    TessSpacing tess_spacing;
    std::uint8_t tess_clockwise;
    std::uint8_t patch_vertices;
    /// For hosts that set them apart, instead of depth_clamp: what is outside the depth range of
    /// the viewport is not drawn, and what is drawn is clamped to it
    std::uint8_t clip_depth;
    std::uint8_t clamp_pixel_depth;
    CoverageModulation coverage_modulation; ///< none unless resolve_color
};

struct DepthStencilBlock {
    struct Face {
        std::uint32_t reference;
        std::uint32_t write_mask;
        std::uint32_t compare_mask;
        StencilOp fail;
        StencilOp depth_fail;
        StencilOp pass;
        CompareOp compare;
    };
    Face front;
    Face back; ///< the front face when the state has one face
    float min_bounds;
    float max_bounds;
    CompareOp depth_compare;
    std::uint8_t depth_test;
    std::uint8_t depth_write;
    std::uint8_t bounds_test;
    std::uint8_t stencil_test;
    std::uint8_t early_tests; ///< tests run before the fragment shader even if it has side effects
    std::uint8_t pad[2];
};

struct BlendBlock {
    struct Target {
        std::uint8_t enable;
        std::uint8_t write_mask; ///< bits 0 to 3: red, green, blue, alpha
        BlendOp color_op;
        BlendFactor src_color;
        BlendFactor dst_color;
        BlendOp alpha_op;
        BlendFactor src_alpha;
        BlendFactor dst_alpha;
    };
    std::array<Target, TargetsBlock::MaxColors> targets;
    std::array<float, 4> constants;
    float alpha_reference;
    CompareOp alpha_compare; ///< Always without alpha test
    std::uint8_t logic_op_enable;
    LogicOp logic_op;
    std::uint8_t written_outputs; ///< bit i: the draw writes a component of color output i
};

/// Does blending read the second color output of the fragment shader
constexpr bool UsesSecondSource(const BlendBlock::Target& target) {
    const auto is_second = [](BlendFactor factor) {
        return factor >= BlendFactor::Src1Color && factor <= BlendFactor::OneMinusSrc1Alpha;
    };
    return is_second(target.src_color) || is_second(target.dst_color) ||
           is_second(target.src_alpha) || is_second(target.dst_alpha);
}

/// What vertex attributes are made of. Strides are with the vertex buffers.
struct VertexInputBlock {
    static constexpr std::size_t Count = 32;
    /// All zero for an attribute that reads no buffer
    struct Attribute {
        std::uint16_t offset;
        std::uint8_t buffer;
        std::uint8_t enable;
        VertexLayout layout;
        VertexNumeric numeric;
        std::uint8_t bgra; ///< 1: the first and third components are swapped in memory
        std::uint8_t pad;
    };
    std::array<Attribute, Count> attributes;
    /// Instances per step of each buffer, 0 when it steps per vertex
    std::array<std::uint32_t, Count> divisors;
    std::uint32_t instanced_mask; ///< bit i: buffer i steps per instance
};

/// Tables that texture and sampler handles index
struct ResourceTablesBlock {
    GpuAddress images;
    GpuAddress samplers;
    std::uint32_t last_image;   ///< last valid index
    std::uint32_t last_sampler; ///< same, the one of images when they are linked
    /// 1: the sampler index of a handle is its image index
    std::uint32_t linked_samplers;
    std::uint32_t texture_buffer_index;
    std::array<std::uint32_t, 8> passthrough_mask;
};

/// Captures of shader outputs in buffers. All zero when it is off.
struct TransformFeedbackBlock {
    static constexpr std::size_t Count = 4;
    static constexpr std::size_t MaxOutputs = 128;
    struct Buffer {
        GpuAddress address;
        std::int32_t size; ///< bytes. Games can set it negative: no limit but the mapped memory
        std::uint32_t stride;
        std::uint32_t stream;       ///< vertex stream of the geometry shader
        std::uint32_t output_count; ///< words captured per vertex
        std::uint32_t enable;
        std::uint32_t pad;
    };
    std::array<Buffer, Count> buffers;
    /// For each word captured per vertex, the shader output word it comes from
    std::array<std::array<std::uint8_t, MaxOutputs>, Count> outputs;
    std::uint32_t enable;
    std::uint32_t pad;
};

enum class BlockKind : std::uint8_t {
    Targets,
    Viewports,
    VertexBuffers,
    Programs,
    Raster,
    DepthStencil,
    Blend,
    VertexInput,
    ResourceTables,
    TransformFeedback,
    Count,
};
constexpr std::size_t NumBlockKinds = static_cast<std::size_t>(BlockKind::Count);

/// Block type of each kind, in BlockKind order
using BlockTypes = std::tuple<TargetsBlock, ViewportsBlock, VertexBuffersBlock, ProgramsBlock,
                              RasterBlock, DepthStencilBlock, BlendBlock, VertexInputBlock,
                              ResourceTablesBlock, TransformFeedbackBlock>;
static_assert(std::tuple_size_v<BlockTypes> == NumBlockKinds);

/// One bit per BlockKind
using KindMask = std::uint16_t;
constexpr KindMask AllKinds = (1U << NumBlockKinds) - 1;
/// Bits of RegisterUse set on the registers of FeedbackState, and on the one that starts and stops
/// the capture
constexpr KindMask FeedbackBit = 0x4000;
constexpr KindMask FeedbackSessionBit = 0x8000;
static_assert((AllKinds & (FeedbackBit | FeedbackSessionBit)) == 0);
constexpr KindMask KindBit(BlockKind kind) {
    return static_cast<KindMask>(1U << static_cast<unsigned>(kind));
}

/// What a write to a register changes: the KindMask of the blocks that read it in the low 16 bits,
/// with the feedback bits above them, then the vertex buffers, one bit each, and the vertex
/// attributes, one bit for two of them.
using RegisterUse = std::uint64_t;

/// The use of each register, with a byte per register. The decode thread looks at it for every
/// register write: a plain table (28 KiB) fights the register files for the first level cache.
struct RegisterUseTable {
    const std::uint8_t* indices{};
    const RegisterUse* uses{};

    RegisterUse operator[](std::size_t method) const {
        return uses[indices[method]];
    }
};

constexpr unsigned UseBuffersShift = 16;
constexpr unsigned UseAttributesShift = 48;
constexpr RegisterUse UseOfBuffer(std::size_t buffer) {
    return RegisterUse{1} << (UseBuffersShift + buffer);
}
constexpr RegisterUse UseOfAttribute(std::size_t attribute) {
    return RegisterUse{1} << (UseAttributesShift + attribute / 2);
}
constexpr RegisterUse AllUses =
    RegisterUse{AllKinds} | RegisterUse{FeedbackBit} | ~RegisterUse{0} << UseBuffersShift;

/// Mask of the vertex buffers written
constexpr std::uint32_t BuffersOf(RegisterUse uses) {
    return static_cast<std::uint32_t>(uses >> UseBuffersShift);
}
/// Mask of the vertex attributes that may be written
constexpr std::uint32_t AttributesOf(RegisterUse uses) {
    std::uint32_t pairs = static_cast<std::uint32_t>(uses >> UseAttributesShift);
    pairs = (pairs | pairs << 8) & 0x00FF00FF;
    pairs = (pairs | pairs << 4) & 0x0F0F0F0F;
    pairs = (pairs | pairs << 2) & 0x33333333;
    pairs = (pairs | pairs << 1) & 0x55555555;
    return pairs * 3;
}
static_assert(AttributesOf(UseOfAttribute(0) | UseOfAttribute(31)) == 0xC0000003 &&
              AttributesOf(AllUses) == ~0U && BuffersOf(AllUses) == ~0U);

/// Blocks are compared and copied as bytes
template <typename T>
inline constexpr bool IsBlock = std::is_trivially_copyable_v<T> &&
                                std::is_standard_layout_v<T> && sizeof(T) % 4 == 0;
static_assert([]<typename... Blocks>(const std::tuple<Blocks...>*) {
    return (IsBlock<Blocks> && ...);
}(static_cast<const BlockTypes*>(nullptr)));
static_assert(sizeof(RasterBlock) == 52 && sizeof(DepthStencilBlock) == 48 &&
                  sizeof(BlendBlock) == 88 && sizeof(VertexInputBlock) == 388 &&
                  sizeof(ResourceTablesBlock) == 64 && sizeof(TransformFeedbackBlock) == 648,
              "Blocks have no hidden padding");

// Uniform buffers are not a block: they change on most draws (76 % in TOTK, nearly every
// content new) and are bound one slot at a time, as NVN binds them. The backend keeps the
// per-slot binding table the CB bind and prefetch methods update.

constexpr std::uint32_t IndexBytes(IndexFormat format) {
    return 1U << static_cast<std::uint32_t>(format);
}

/// Where shaders read the draw parameters (base vertex, base instance, draw index)
enum class DrawParameterSource : std::uint32_t {
    Guest, ///< the constant buffer the guest fills
    Host,  ///< the draw. A frontend that replaces a guest macro sets it.
};

enum class DrawParameter : std::uint32_t {
    BaseVertex,
    BaseInstance,
    DrawIndex,
};

/// The arguments of a draw. The GPU reads the ones of an indirect draw from a buffer: there the
/// counts are what is known without it, and 0 when nothing is.
struct DrawArgs {
    GpuAddress index_address; ///< first byte of the index buffer, 0 when there is none
    GpuAddress index_limit;   ///< last valid byte of the index buffer
    std::uint32_t first;      ///< first index, or first vertex
    std::uint32_t count;      ///< index or vertex count
    std::int32_t base_vertex;
    std::uint32_t base_instance;
    std::uint32_t instance_count;
    Topology topology;
    IndexFormat index_format;
    std::uint8_t indexed;
    /// 1: shaders read the draw parameters from the draw, not from a uniform buffer the guest
    /// fills (a frontend that replaces a guest macro sets it)
    std::uint8_t host_draw_parameters;
};

/// Is the depth bias applied to draws of this topology
inline bool DepthBiasApplies(const RasterBlock& raster, Topology topology) {
    switch (topology) {
    case Topology::Points:
        return raster.depth_bias_points != 0;
    case Topology::Lines:
    case Topology::LineLoop:
    case Topology::LineStrip:
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        return raster.depth_bias_lines != 0;
    default:
        return raster.depth_bias_polygons != 0;
    }
}

/// Where the GPU reads the arguments of an indirect draw
struct IndirectArgs {
    bool is_byte_count;
    bool is_indexed;
    bool include_count;
    GpuAddress count_start_address;
    GpuAddress indirect_start_address;
    std::size_t buffer_size;
    std::size_t max_draw_counts;
    std::size_t stride;
    /// Mask the macro applies to the instance count it reads from memory. Only draws whose
    /// vertex and geometry stages run as compute apply it to arguments on the GPU.
    std::uint32_t instance_mask{0xFFFFFFFF};
};

struct DrawCommand {
    std::array<BlockId, NumBlockKinds> blocks;
    DrawArgs args;
    IndirectArgs indirect; ///< of the last indirect draw
    /// The indices of an indexed draw that has them in its commands, not in a buffer. They are
    /// there until the draw returns.
    std::span<const std::uint8_t> inline_indices;
};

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
