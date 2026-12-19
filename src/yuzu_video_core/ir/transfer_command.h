// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace VideoCommon::IR {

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
