// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <utility>

#include "common/div_ceil.h"
#include "module_common/log.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/renderer_metal/mtl_tile_memory.h"

namespace Metal {

namespace {
constexpr MTL::SparsePageSize PAGE_SIZE = MTL::SparsePageSize64;
constexpr uint32_t PAGE_BYTES = 64 * 1024;
constexpr uint32_t TILES_PER_BLOCK = VideoCommon::TileBlocks::TILES_PER_BLOCK;
} // Anonymous namespace

TileMemory::TileMemory(const Device& device_) : device{device_} {
    if (device.GetDevice()->supportsPlacementSparse()) {
        event = Adopt(device.GetDevice()->newEvent());
    }
}

TileMemory::~TileMemory() {
    for (const Owned<MTL::Heap>& heap : heaps) {
        device.RemoveResidentAllocation(heap.get());
    }
}

std::unique_ptr<TiledTexture> TileMemory::CreateTexture(MTL::TextureDescriptor* descriptor,
                                                        Owned<MTL::Texture>& created) {
    if (!event) {
        return nullptr;
    }
    const MTL::Size tile = device.GetDevice()->sparseTileSize(
        descriptor->textureType(), descriptor->pixelFormat(), descriptor->sampleCount(), PAGE_SIZE);
    if (tile.width == 0 || tile.height == 0 || tile.depth == 0) {
        return nullptr;
    }
    descriptor->setStorageMode(MTL::StorageModePrivate);
    descriptor->setPlacementSparsePageSize(PAGE_SIZE);
    Owned<MTL::Texture> texture = Adopt(device.GetDevice()->newTexture(descriptor));
    descriptor->setPlacementSparsePageSize(static_cast<MTL::SparsePageSize>(0));
    if (!texture) {
        return nullptr;
    }
    const uint32_t num_levels = static_cast<uint32_t>(descriptor->mipmapLevelCount());
    const uint32_t first_tail_level =
        std::min(static_cast<uint32_t>(texture->firstMipmapInTail()), num_levels);
    if (first_tail_level == 0) {
        return nullptr;
    }
    std::unique_ptr<TiledTexture> tiled = std::make_unique<TiledTexture>();
    tiled->texture = texture.get();
    tiled->layout = {
        .tile{static_cast<uint32_t>(tile.width), static_cast<uint32_t>(tile.height),
              static_cast<uint32_t>(tile.depth)},
        .tile_bytes = PAGE_BYTES,
        .first_tail_level = static_cast<int32_t>(first_tail_level),
    };
    if (first_tail_level < num_levels) {
        const uint32_t num_tiles = Common::DivCeil(
            static_cast<uint32_t>(texture->tailSizeInBytes()), PAGE_BYTES);
        for (uint32_t layer = 0; layer < descriptor->arrayLength(); ++layer) {
            const Run run = Allocate(num_tiles);
            if (!run) {
                std::ranges::for_each(tiled->tails, [this](const Run& tail) { Free(tail); });
                return nullptr;
            }
            tiled->tails.push_back(run);
        }
        std::scoped_lock lock{mutex};
        for (uint32_t layer = 0; layer < tiled->tails.size(); ++layer) {
            tails.push_back({texture.get(), first_tail_level, layer, tiled->tails[layer]});
        }
    }
    device.AddResidentAllocation(texture.get());
    created = std::move(texture);
    return tiled;
}

TileMemory::Run TileMemory::Allocate(uint32_t count) {
    std::scoped_lock lock{mutex};
    if (const std::optional<Run> run = blocks.Allocate(count)) {
        return *run;
    }
    if (count == 0 || count > TILES_PER_BLOCK) {
        return {};
    }
    MTL::HeapDescriptor* const descriptor = MTL::HeapDescriptor::alloc()->init();
    descriptor->setType(MTL::HeapTypePlacement);
    descriptor->setStorageMode(MTL::StorageModePrivate);
    descriptor->setMaxCompatiblePlacementSparsePageSize(PAGE_SIZE);
    descriptor->setSize(NS::UInteger{TILES_PER_BLOCK} * PAGE_BYTES);
    Owned<MTL::Heap> heap = Adopt(device.GetDevice()->newHeap(descriptor));
    descriptor->release();
    if (!heap) {
        static uint32_t logged{};
        if (logged++ < 32) {
            LOG_ERROR(Render_Metal, "No memory for a part of a sparse texture");
        }
        return {};
    }
    device.AddResidentAllocation(heap.get());
    const uint32_t block = blocks.AddBlock();
    if (block >= heaps.size()) {
        heaps.resize(block + 1);
    }
    heaps[block] = std::move(heap);
    return blocks.Allocate(count).value_or(Run{});
}

void TileMemory::Free(const Run& run) {
    std::scoped_lock lock{mutex};
    // An empty block is kept for the next tiles
    if (blocks.Free(run) && blocks.NumEmpty() > 1) {
        blocks.RemoveBlock(run.block);
        device.RemoveResidentAllocation(heaps[run.block].get());
        heaps[run.block].reset();
    }
}

bool TileMemory::TakeBack(TiledTexture& texture, uint32_t index) {
    const std::optional<Run> kept = changes.TakeBack(texture.texture, index);
    if (!kept) {
        return false;
    }
    texture.pages[index] = *kept;
    return true;
}

bool TileMemory::AllocateTile(TiledTexture& texture, uint32_t index) {
    texture.pages[index] = Allocate(1);
    return static_cast<bool>(texture.pages[index]);
}

void TileMemory::FreeTile(TiledTexture& texture, uint32_t index) {
    Free(std::exchange(texture.pages[index], Run{}));
}

void TileMemory::Map(const TiledTexture& texture, uint32_t index,
                     const VideoCommon::ImageTile& tile) {
    changes.Map(texture.texture, index, tile, texture.pages[index]);
}

void TileMemory::Unmap(TiledTexture& texture, uint32_t index, const VideoCommon::ImageTile& tile,
                       uint64_t tick) {
    changes.Unmap(texture.texture, index, tile, std::exchange(texture.pages[index], Run{}), tick);
}

void TileMemory::KeepTiles(TiledTexture& texture) {
    changes.TakeBackAll(texture.texture, [&texture](uint32_t index, const Run& memory) {
        texture.pages[index] = memory;
    });
}

void TileMemory::Release(TiledTexture& texture, uint64_t tick) {
    std::vector<Run> runs = std::move(texture.pages);
    runs.insert(runs.end(), texture.tails.begin(), texture.tails.end());
    std::erase_if(runs, [](const Run& run) { return !run; });
    changes.Forget(texture.texture, runs, tick);
    std::scoped_lock lock{mutex};
    std::erase_if(tails, [&](const Tail& tail) { return tail.texture == texture.texture; });
}

void TileMemory::Defer(Binds&& binds) {
    deferred.tiles.insert(deferred.tiles.end(), binds.tiles.begin(), binds.tiles.end());
    deferred.tails.insert(deferred.tails.end(), binds.tails.begin(), binds.tails.end());
}

void TileMemory::Submit(MTL4::CommandQueue* queue, Binds&& taken) {
    if (!deferred.Empty()) [[unlikely]] {
        Defer(std::move(taken));
        taken = std::exchange(deferred, {});
    }
    const Binds& binds = taken;
    if (binds.Empty()) {
        return;
    }
    using Operation = MTL4::UpdateSparseTextureMappingOperation;
    // A call takes the operations of one texture with one heap, or none for tiles to unmap. The
    // changes come in order, tiles to unmap first.
    struct Update {
        MTL::Texture* texture;
        Owned<MTL::Heap> heap;
        std::vector<Operation> operations;
    };
    std::vector<Update> updates;
    const auto add = [&](MTL::Texture* texture, const Owned<MTL::Heap>& heap,
                         const Operation& operation) {
        std::vector<Update>::iterator it = std::ranges::find_if(updates, [&](const Update& update) {
            return update.texture == texture && update.heap.get() == heap.get();
        });
        if (it == updates.end()) {
            it = updates.insert(it, {texture, heap, {}});
        }
        it->operations.push_back(operation);
    };
    {
        std::scoped_lock lock{mutex};
        for (const Changes::Change& change : binds.tiles) {
            const VideoCommon::ImageTile& tile = change.tile;
            add(change.image, change.is_mapped ? heaps[change.memory.block] : Owned<MTL::Heap>{},
                {
                    .mode = change.is_mapped ? MTL::SparseTextureMappingModeMap
                                             : MTL::SparseTextureMappingModeUnmap,
                    .textureRegion = MTL::Region::Make3D(tile.position.x, tile.position.y,
                                                         tile.position.z, 1, 1, 1),
                    .textureLevel = static_cast<NS::UInteger>(tile.level),
                    .textureSlice = static_cast<NS::UInteger>(tile.layer),
                    .heapOffset = change.is_mapped ? change.memory.first : 0,
                });
        }
        for (const Tail& tail : binds.tails) {
            add(tail.texture, heaps[tail.run.block],
                {
                    .mode = MTL::SparseTextureMappingModeMap,
                    .textureRegion = MTL::Region::Make3D(0, 0, 0, tail.run.count, 1, 1),
                    .textureLevel = tail.level,
                    .textureSlice = tail.layer,
                    .heapOffset = tail.run.first,
                });
        }
    }
    // The submissions before still read the tiles to unmap, and this one needs the new ones
    queue->signalEvent(event.get(), ++last_value);
    queue->wait(event.get(), last_value);
    for (const Update& update : updates) {
        queue->updateTextureMappings(update.texture, update.heap.get(), update.operations.data(),
                                     update.operations.size());
    }
    queue->signalEvent(event.get(), ++last_value);
    queue->wait(event.get(), last_value);
}

} // namespace Metal
