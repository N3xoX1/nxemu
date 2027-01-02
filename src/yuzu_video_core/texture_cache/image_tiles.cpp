// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "common/alignment.h"
#include "common/asserts.h"
#include "common/div_ceil.h"
#include "yuzu_video_core/texture_cache/image_info.h"
#include "yuzu_video_core/texture_cache/image_tiles.h"
#include "yuzu_video_core/texture_cache/util.h"

namespace VideoCommon {

using VideoCore::Surface::DefaultBlockHeight;
using VideoCore::Surface::DefaultBlockWidth;

ImageTiles::ImageTiles(const ImageInfo& info, const TileLayout& layout_)
    : layout{layout_}, size{info.size}, num_levels{info.resources.levels},
      num_layers{info.resources.layers}, format{info.format} {
    ASSERT(layout.tile.width != 0 && layout.tile.height != 0 && layout.tile.depth != 0);
    layout.first_tail_level = std::min(layout.first_tail_level, num_levels);
    levels.reserve(layout.first_tail_level);
    for (int32_t level = 0; level < layout.first_tail_level; ++level) {
        Level& added = levels.emplace_back(MakeLevel(level));
        added.first_tile = tiles_per_layer;
        tiles_per_layer += added.num_tiles.width * added.num_tiles.height * added.num_tiles.depth;
    }
    bound.resize(size_t{tiles_per_layer} * num_layers);
}

ImageTiles::Level ImageTiles::MakeLevel(int32_t level) const {
    const Extent3D level_size = MipSize(size, static_cast<uint32_t>(level));
    return Level{
        .size = level_size,
        .num_tiles{
            .width = Common::DivCeil(level_size.width, layout.tile.width),
            .height = Common::DivCeil(level_size.height, layout.tile.height),
            .depth = Common::DivCeil(level_size.depth, layout.tile.depth),
        },
    };
}

ImageTiles::Change ImageTiles::Update(std::span<const BufferImageCopy> copies) {
    std::vector<bool> needed(bound.size());
    for (const BufferImageCopy& copy : copies) {
        const int32_t level_index = copy.image_subresource.base_level;
        if (level_index >= layout.first_tail_level) {
            continue;
        }
        const Level& level = levels[level_index];
        const Extent3D& tile = layout.tile;
        const uint32_t x = static_cast<uint32_t>(copy.image_offset.x);
        const uint32_t y = static_cast<uint32_t>(copy.image_offset.y);
        const uint32_t z = static_cast<uint32_t>(copy.image_offset.z);
        const uint32_t end_x = Common::DivCeil(x + copy.image_extent.width, tile.width);
        const uint32_t end_y = Common::DivCeil(y + copy.image_extent.height, tile.height);
        const uint32_t end_z = Common::DivCeil(z + copy.image_extent.depth, tile.depth);
        for (int32_t i = 0; i < copy.image_subresource.num_layers; ++i) {
            const uint32_t layer = static_cast<uint32_t>(copy.image_subresource.base_layer + i);
            const uint32_t first = layer * tiles_per_layer + level.first_tile;
            for (uint32_t tile_z = z / tile.depth; tile_z < end_z; ++tile_z) {
                for (uint32_t tile_y = y / tile.height; tile_y < end_y; ++tile_y) {
                    const uint32_t row =
                        first + (tile_z * level.num_tiles.height + tile_y) * level.num_tiles.width;
                    std::fill(needed.begin() + row + x / tile.width, needed.begin() + row + end_x,
                              true);
                }
            }
        }
    }
    Change change;
    for (uint32_t index = 0; index < needed.size(); ++index) {
        if (needed[index] != bound[index]) {
            (needed[index] ? change.added : change.removed).push_back(index);
        }
    }
    bound = std::move(needed);
    num_bound += static_cast<uint32_t>(change.added.size());
    num_bound -= static_cast<uint32_t>(change.removed.size());
    lacks_memory = false;
    return change;
}

void ImageTiles::Remove(uint32_t index) {
    if (bound[index]) {
        bound[index] = false;
        --num_bound;
        lacks_memory = true;
    }
}

ImageTile ImageTiles::At(uint32_t index) const {
    const uint32_t in_layer = index % tiles_per_layer;
    const std::vector<Level>::const_iterator next =
        std::ranges::upper_bound(levels, in_layer, {}, &Level::first_tile);
    const Level& level = *std::prev(next);
    ImageTile tile = TileOf(level, in_layer - level.first_tile);
    tile.level = static_cast<int32_t>(&level - levels.data());
    tile.layer = static_cast<int32_t>(index / tiles_per_layer);
    return tile;
}

ImageTile ImageTiles::TileOf(const Level& level, uint32_t index) const {
    const uint32_t x = index % level.num_tiles.width;
    const uint32_t y = index / level.num_tiles.width % level.num_tiles.height;
    const uint32_t z = index / level.num_tiles.width / level.num_tiles.height;
    const Extent3D begin{x * layout.tile.width, y * layout.tile.height, z * layout.tile.depth};
    return ImageTile{
        .position{static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(z)},
        .offset{static_cast<int32_t>(begin.width), static_cast<int32_t>(begin.height),
                static_cast<int32_t>(begin.depth)},
        .extent{
            .width = std::min(layout.tile.width, level.size.width - begin.width),
            .height = std::min(layout.tile.height, level.size.height - begin.height),
            .depth = std::min(layout.tile.depth, level.size.depth - begin.depth),
        },
    };
}

BufferImageCopy ImageTiles::ClearCopy(const ImageTile& tile) const {
    return BufferImageCopy{
        .buffer_offset = 0,
        .buffer_size = layout.tile_bytes,
        // Tight around the tile: it fits in tile_bytes, also for the levels without tiles
        .buffer_row_length = Common::AlignUp(tile.extent.width, DefaultBlockWidth(format)),
        .buffer_image_height = Common::AlignUp(tile.extent.height, DefaultBlockHeight(format)),
        .image_subresource{
            .base_level = tile.level,
            .base_layer = tile.layer,
            .num_layers = 1,
        },
        .image_offset = tile.offset,
        .image_extent = tile.extent,
    };
}

boost::container::small_vector<BufferImageCopy, 16> ImageTiles::ClearCopies(
    std::span<const uint32_t> indices) const {
    boost::container::small_vector<BufferImageCopy, 16> copies;
    copies.reserve(indices.size());
    for (const uint32_t index : indices) {
        copies.push_back(ClearCopy(At(index)));
    }
    return copies;
}

boost::container::small_vector<BufferImageCopy, 16> ImageTiles::ClearTailCopies() const {
    boost::container::small_vector<BufferImageCopy, 16> copies;
    for (int32_t layer = 0; layer < num_layers; ++layer) {
        for (int32_t index = layout.first_tail_level; index < num_levels; ++index) {
            const Level level = MakeLevel(index);
            const Extent3D& num_tiles = level.num_tiles;
            for (uint32_t i = 0; i < num_tiles.width * num_tiles.height * num_tiles.depth; ++i) {
                ImageTile tile = TileOf(level, i);
                tile.level = index;
                tile.layer = layer;
                copies.push_back(ClearCopy(tile));
            }
        }
    }
    return copies;
}

} // namespace VideoCommon
