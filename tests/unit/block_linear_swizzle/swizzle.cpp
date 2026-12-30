// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Block linear copies against the address of each byte, for whole textures and for rectangles.

#include <algorithm>
#include <cstdio>
#include <random>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/div_ceil.h"
#include "yuzu_video_core/textures/decoders.h"

namespace {

using namespace Tegra::Texture;

struct Layout {
    uint32_t bytes_per_pixel;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t block_height;
    uint32_t block_depth;
    uint32_t stride;

    size_t GobsInX() const {
        return Common::DivCeil(stride, GOB_SIZE_X);
    }

    size_t SliceSize() const {
        return Common::DivCeil(height, GOB_SIZE_Y << block_height) *
               (GobsInX() << (GOB_SIZE_SHIFT + block_height + block_depth));
    }

    size_t TiledSize() const {
        return Common::DivCeil(depth, 1U << block_depth) * SliceSize();
    }

    // Byte x of row y of slice z
    size_t Address(uint32_t x, uint32_t y, uint32_t z) const {
        static constexpr SwizzleTable TABLE = MakeSwizzleTable();
        const size_t block = GobsInX() << (GOB_SIZE_SHIFT + block_height + block_depth);
        const uint32_t gob_y = y / GOB_SIZE_Y;
        return (z >> block_depth) * SliceSize() +
               (size_t{z % (1U << block_depth)} << (GOB_SIZE_SHIFT + block_height)) +
               (gob_y >> block_height) * block + size_t{gob_y % (1U << block_height)} * GOB_SIZE +
               (size_t{x / GOB_SIZE_X} << (GOB_SIZE_SHIFT + block_height + block_depth)) +
               TABLE[y % GOB_SIZE_Y][x % GOB_SIZE_X];
    }
};

std::mt19937 rng{1};

// The generator gives 64-bit values with some standard libraries
uint32_t Random(uint32_t bound) {
    return static_cast<uint32_t>(rng() % bound);
}

std::vector<uint8_t> RandomBytes(size_t size) {
    std::vector<uint8_t> bytes(size);
    std::ranges::generate(bytes, [] { return static_cast<uint8_t>(rng()); });
    return bytes;
}

bool Check(bool passed, const char* what, const Layout& l) {
    if (!passed) {
        std::fprintf(stderr, "FAIL: %s %ux%ux%u bpp %u block %u,%u stride %u\n", what, l.width,
                     l.height, l.depth, l.bytes_per_pixel, l.block_height, l.block_depth, l.stride);
    }
    return passed;
}

bool CheckTexture(Layout l, uint32_t alignment) {
    l.stride = Common::AlignUpLog2(l.width, alignment) * l.bytes_per_pixel;
    const uint32_t pitch = l.width * l.bytes_per_pixel;
    const std::vector<uint8_t> tiled = RandomBytes(l.TiledSize());
    const std::vector<uint8_t> linear = RandomBytes(size_t{pitch} * l.height * l.depth);
    std::vector<uint8_t> expected_linear(linear.size());
    std::vector<uint8_t> expected_tiled(tiled.size(), 0xab);
    for (uint32_t z = 0; z < l.depth; ++z) {
        for (uint32_t y = 0; y < l.height; ++y) {
            for (uint32_t x = 0; x < pitch; ++x) {
                const size_t offset = (size_t{z} * l.height + y) * pitch + x;
                expected_linear[offset] = tiled[l.Address(x, y, z)];
                expected_tiled[l.Address(x, y, z)] = linear[offset];
            }
        }
    }
    std::vector<uint8_t> out_linear(linear.size());
    UnswizzleTexture(out_linear, tiled, l.bytes_per_pixel, l.width, l.height, l.depth,
                     l.block_height, l.block_depth, alignment);
    // The padding of the texture keeps its bytes
    std::vector<uint8_t> out_tiled(tiled.size(), 0xab);
    SwizzleTexture(out_tiled, linear, l.bytes_per_pixel, l.width, l.height, l.depth,
                   l.block_height, l.block_depth, alignment);
    return Check(out_linear == expected_linear, "unswizzle", l) &&
           Check(out_tiled == expected_tiled, "swizzle", l);
}

bool CheckRectangle(Layout l) {
    l.stride = Common::AlignUpLog2(l.width * l.bytes_per_pixel, GOB_SIZE_X_SHIFT);
    const uint32_t origin_x = Random(l.width);
    const uint32_t origin_y = Random(l.height);
    const uint32_t extent_x = 1 + Random(l.width - origin_x);
    const uint32_t slice_lines = l.height - origin_y;
    const uint32_t lines = 1 + Random(slice_lines * l.depth);
    const uint32_t row = extent_x * l.bytes_per_pixel;
    const uint32_t pitch = row + Random(40);
    const std::vector<uint8_t> tiled = RandomBytes(l.TiledSize());
    const std::vector<uint8_t> linear = RandomBytes(size_t{pitch} * l.height * l.depth);
    std::vector<uint8_t> expected_linear(linear.size(), 0xab);
    std::vector<uint8_t> expected_tiled(tiled.size(), 0xab);
    const uint32_t extent_y = std::min(lines, slice_lines);
    // The lines go on in the next slices, without a gap in linear memory
    for (uint32_t i = 0; i < lines; ++i) {
        const uint32_t z = i / extent_y;
        const uint32_t y = i % extent_y;
        for (uint32_t x = 0; x < row; ++x) {
            const size_t address = l.Address(origin_x * l.bytes_per_pixel + x, origin_y + y, z);
            const size_t offset = size_t{i} * pitch + x;
            expected_linear[offset] = tiled[address];
            expected_tiled[address] = linear[offset];
        }
    }
    std::vector<uint8_t> out_linear(linear.size(), 0xab);
    UnswizzleSubrect(out_linear, tiled, l.bytes_per_pixel, l.width, l.height, l.depth, origin_x,
                     origin_y, extent_x, lines, l.block_height, l.block_depth, pitch);
    std::vector<uint8_t> out_tiled(tiled.size(), 0xab);
    SwizzleSubrect(out_tiled, linear, l.bytes_per_pixel, l.width, l.height, l.depth, origin_x,
                   origin_y, extent_x, lines, l.block_height, l.block_depth, pitch);
    return Check(out_linear == expected_linear, "unswizzle rectangle", l) &&
           Check(out_tiled == expected_tiled, "swizzle rectangle", l);
}

} // Anonymous namespace

int main() {
    for (uint32_t i = 0; i < 6000; ++i) {
        const Layout layout{
            .bytes_per_pixel = 1U << Random(5),
            .width = 1 + Random(i % 4 == 0 ? 200 : 40),
            .height = 1 + Random(70),
            .depth = i % 3 == 0 ? 1 + Random(5) : 1,
            .block_height = Random(6),
            .block_depth = Random(3),
            .stride = 0,
        };
        if (!CheckTexture(layout, Random(7)) || !CheckRectangle(layout)) {
            return 1;
        }
    }
    std::puts("PASS: block linear swizzle");
    return 0;
}
