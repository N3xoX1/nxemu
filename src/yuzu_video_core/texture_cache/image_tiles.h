// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {

struct ImageInfo;

/// How the host cuts an image into tiles that each have their own memory
struct TileLayout {
    /// In texels
    Extent3D tile{};
    uint32_t tile_bytes = 0;
    /// The levels from this one on are too small for tiles: they always have memory
    int32_t first_tail_level = 0;
};

/// Place of a tile in its image
struct ImageTile {
    int32_t level = 0;
    int32_t layer = 0;
    /// In tiles
    Offset3D position{};
    /// In texels. The last tiles of a row can stick out of the level: the extent does not.
    Offset3D offset{};
    Extent3D extent{};
};

/// The tiles of an image, and which of them have memory
class ImageTiles {
public:
    explicit ImageTiles(const ImageInfo& info, const TileLayout& layout);

    struct Change {
        std::vector<uint32_t> added;
        std::vector<uint32_t> removed;
    };

    /// Gives memory to the tiles that these copies touch, and takes it from the others.
    [[nodiscard]] Change Update(std::span<const BufferImageCopy> copies);

    /// For a tile the host had no memory for. The next update adds it again.
    void Remove(uint32_t index);

    /// Whether the host had no memory for some of the tiles of the last update
    [[nodiscard]] bool LacksMemory() const noexcept {
        return lacks_memory;
    }

    [[nodiscard]] ImageTile At(uint32_t index) const;

    [[nodiscard]] bool IsBound(uint32_t index) const {
        return bound[index];
    }
    [[nodiscard]] uint32_t Count() const noexcept {
        return static_cast<uint32_t>(bound.size());
    }
    [[nodiscard]] uint64_t BoundBytes() const noexcept {
        return uint64_t{num_bound} * layout.tile_bytes;
    }
    [[nodiscard]] const TileLayout& Layout() const noexcept {
        return layout;
    }

    /// Copies of the same tile_bytes zeros at the start of a buffer over whole tiles
    [[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> ClearCopies(
        std::span<const uint32_t> indices) const;

    /// The same over the levels too small for tiles
    [[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> ClearTailCopies() const;

private:
    struct Level {
        Extent3D size{};
        Extent3D num_tiles{};
        uint32_t first_tile = 0;
    };

    [[nodiscard]] Level MakeLevel(int32_t level) const;
    [[nodiscard]] ImageTile TileOf(const Level& level, uint32_t index) const;
    [[nodiscard]] BufferImageCopy ClearCopy(const ImageTile& tile) const;

    TileLayout layout;
    Extent3D size{};
    int32_t num_levels = 0;
    int32_t num_layers = 0;
    VideoCore::Surface::PixelFormat format{};
    /// Those with tiles
    std::vector<Level> levels;
    /// The tiles of a layer come after all those of the layer before
    uint32_t tiles_per_layer = 0;
    std::vector<bool> bound;
    uint32_t num_bound = 0;
    bool lacks_memory = false;
};

} // namespace VideoCommon
