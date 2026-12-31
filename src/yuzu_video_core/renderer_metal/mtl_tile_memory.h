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
    using Run = VideoCommon::TileBlocks::Run;
    using Changes = VideoCommon::TileChanges<MTL::Texture*, Run>;

    struct Tail {
        MTL::Texture* texture;
        uint32_t level;
        uint32_t layer;
        Run run;
    };

public:
    /// What to map before a submission
    struct Binds {
        std::vector<Changes::Change> tiles;
        std::vector<Tail> tails;

        [[nodiscard]] bool Empty() const noexcept {
            return tiles.empty() && tails.empty();
        }
    };

    explicit TileMemory(const Device& device);
    ~TileMemory();

    /// Creates `texture`. Null when the device does not cut this kind of texture into tiles.
    [[nodiscard]] std::unique_ptr<TiledTexture> CreateTexture(MTL::TextureDescriptor* descriptor,
                                                              Owned<MTL::Texture>& texture);

    /// Gives a tile the memory it was about to lose. False when it has none any more.
    [[nodiscard]] bool TakeBack(TiledTexture& texture, uint32_t index);

    /// Finds memory for a tile. False when there is none. The tile gets it with Map, or gives it
    /// back with FreeTile.
    [[nodiscard]] bool AllocateTile(TiledTexture& texture, uint32_t index);
    void FreeTile(TiledTexture& texture, uint32_t index);

    /// The tile gets its new memory before the submission being recorded. It holds anything: the
    /// commands that clear it must be in the same submission.
    void Map(const TiledTexture& texture, uint32_t index, const VideoCommon::ImageTile& tile);

    /// The commands of the tick being recorded can still read the tile
    void Unmap(TiledTexture& texture, uint32_t index, const VideoCommon::ImageTile& tile,
               uint64_t tick);

    /// The texture will not be used any more, and is destroyed after the tick being recorded: no
    /// tile can lose its memory after it
    void KeepTiles(TiledTexture& texture);

    /// The texture is about to be destroyed
    void Release(TiledTexture& texture, uint64_t tick);

    /// Mappings to change before the submission `tick`. To call when its last command is recorded,
    /// before any command of the next one: the worker that commits it can be late, and must not
    /// take the changes of the next ones. `is_free` tells which ticks the GPU is done with.
    template <typename IsFree>
    [[nodiscard]] Binds Take(uint64_t tick, IsFree&& is_free) {
        if (!event) {
            return {};
        }
        changes.Reclaim(is_free, [this](const Run& run) { Free(run); });
        Binds binds{.tiles = changes.Take(tick), .tails{}};
        std::scoped_lock lock{mutex};
        binds.tails.swap(tails);
        return binds;
    }

    /// Changes the mappings after what is already in the queue, and before what comes next
    void Submit(MTL4::CommandQueue* queue, Binds&& binds);

    /// Keeps the changes of a submission that could not be committed for the next one
    void Defer(Binds&& binds);

private:
    [[nodiscard]] Run Allocate(uint32_t count);
    void Free(const Run& run);

    const Device& device;
    Owned<MTL::Event> event;
    /// Only used by the thread that submits
    uint64_t last_value = 0;
    /// The same. Of the submissions that could not be committed.
    Binds deferred;
    Changes changes;

    /// Of what is below
    std::mutex mutex;
    VideoCommon::TileBlocks blocks;
    /// Memory of each block
    std::vector<Owned<MTL::Heap>> heaps;
    std::vector<Tail> tails;
};

} // namespace Metal
