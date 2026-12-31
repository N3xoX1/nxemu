// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace VideoCore::Surface {
enum class PixelFormat;
}

namespace VideoCommon::IR {

struct DrawTextureCommand {
    float dst_x0, dst_y0, dst_x1, dst_y1;
    float src_x0, src_y0, src_x1, src_y1;
    std::uint32_t src_sampler;
    std::uint32_t src_texture;
};

struct BlitSurface {
    std::uint64_t address;
    VideoCore::Surface::PixelFormat format;
    std::uint32_t width, height, depth, layer, pitch;
    std::uint32_t block_width, block_height, block_depth;
    bool linear;
};

enum class BlitFilter : std::uint32_t {
    Point = 0,
    Bilinear = 1,
};

enum class BlitOperation : std::uint32_t {
    SrcCopyAnd = 0,
    ROPAnd = 1,
    Blend = 2,
    SrcCopy = 3,
    ROP = 4,
    SrcCopyPremult = 5,
    BlendPremult = 6,
    /// Not a guest operation: a copy that decodes sRGB colors
    SrcCopySrgbToLinear = 7,
};

struct BlitConfig {
    BlitOperation operation;
    BlitFilter filter;
    bool must_accelerate;
    std::int32_t dst_x0;
    std::int32_t dst_y0;
    std::int32_t dst_x1;
    std::int32_t dst_y1;
    std::int32_t src_x0;
    std::int32_t src_y0;
    std::int32_t src_x1;
    std::int32_t src_y1;
};


struct BufferCopyCommand {
    std::uint64_t source;
    std::uint64_t destination;
    std::uint64_t bytes;
};

struct BufferClearCommand {
    std::uint64_t destination;
    std::uint64_t words;
    std::uint32_t value;
};

struct ImageCopy {
    std::uint32_t length_x{};
    std::uint32_t length_y{};
};

/// Decoded layout of a tiled guest image. Block extents are log2 values.
struct ImageLayout {
    struct {
        std::uint32_t width, height, depth, gob_height;
    } block_size;
    std::uint32_t width, height, depth, layer;
    struct {
        std::uint32_t x, y;
    } origin;
};

struct ImageOperand {
    std::uint32_t bytes_per_pixel;
    ImageLayout params;
    std::uint64_t address;
};

struct BufferOperand {
    std::uint32_t pitch;
    std::uint32_t width;
    std::uint32_t height;
    std::uint64_t address;
};

} // namespace VideoCommon::IR
