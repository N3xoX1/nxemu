// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/texture_cache/tile_blocks.h"
#include "yuzu_video_core/texture_cache/tile_changes.h"

namespace Metal {

class Device;

/// The memory of a texture with tiles
struct TiledTexture {
    MTL::Texture* texture = nullptr;
    VideoCommon::TileLayout layout;
    /// Memory of the levels too small for tiles, one for each layer
    std::vector<VideoCommon::TileBlocks::Run> tails;
    /// Memory of each tile, or an empty run
    std::vector<VideoCommon::TileBlocks::Run> pages;
};

/// Gives device memory to the tiles of textures, with placement sparse textures.
class TileMemory {
public:
    explicit TileMemory(const Device& device);
    ~TileMemory();

    /// Creates `texture`. Null when the device does not cut this kind of texture into tiles.
    [[nodiscard]] std::unique_ptr<TiledTexture> CreateTexture(MTL::TextureDescriptor* descriptor,
                                                              Owned<MTL::Texture>& texture);

    /// Gives memory to a tile. Returns true when it is new: it then holds anything.
    /// An empty run is left in the page when there is none.
    bool Map(TiledTexture& texture, uint32_t index, const VideoCommon::ImageTile& tile);

    /// The commands of the tick being recorded can still read the tile
    void Unmap(TiledTexture& texture, uint32_t index, const VideoCommon::ImageTile& tile,
               uint64_t tick);

    /// The texture is about to be destroyed
    void Release(TiledTexture& texture, uint64_t tick);

    /// Changes the mappings between the submission before `tick` and `tick`, which is about to be
    /// committed. `is_free` tells which ticks the GPU is done with.
    template <typename IsFree>
    void Submit(MTL4::CommandQueue* queue, uint64_t tick, IsFree&& is_free) {
        changes.Reclaim(is_free, [this](const Run& run) { Free(run); });
        UpdateMappings(queue, changes.Take(tick));
    }

private:
    using Run = VideoCommon::TileBlocks::Run;
    using Changes = VideoCommon::TileChanges<MTL::Texture*, Run>;

    struct Tail {
        MTL::Texture* texture;
        uint32_t level;
        uint32_t layer;
        Run run;
    };

    [[nodiscard]] Run Allocate(uint32_t count);
    void Free(const Run& run);
    void UpdateMappings(MTL4::CommandQueue* queue, std::span<const Changes::Change> tiles);

    const Device& device;
    Owned<MTL::Event> event;
    /// Only used by the thread that submits
    uint64_t last_value = 0;
    Changes changes;

    /// Of what is below
    std::mutex mutex;
    VideoCommon::TileBlocks blocks;
    /// Memory of each block
    std::vector<Owned<MTL::Heap>> heaps;
    std::vector<Tail> tails;
};

} // namespace Metal
