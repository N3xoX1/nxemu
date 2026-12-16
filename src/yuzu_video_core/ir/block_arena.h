// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Storage of the GPU IR blocks: a block is written once and never changes, so a draw can be read
// by another thread after the frontend moved on to the next state.
//
// Blocks are placed one after the other in a chunk. When it is full the owner moves to another
// one, and copies the blocks that are still current there: all the blocks of a draw are then in
// one chunk, and holding the lease of that chunk keeps them. A chunk nobody leases is reused, so
// a consumer that draws at once (no lease) only ever uses two of them.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

namespace VideoCommon::IR {

class BlockArena {
public:
    static constexpr std::size_t ChunkBytes = 64 * 1024;
    static constexpr std::size_t Alignment = 16;

    /// Keeps the blocks of a chunk as they are. Taken on the thread that owns the arena, can be
    /// released on any thread.
    using Lease = std::shared_ptr<const void>;

    BlockArena() {
        chunks.push_back(std::make_shared<Chunk>());
        current = chunks.back();
    }

    template <typename Block>
    bool Fits() const {
        return current->used + Padded<Block>() <= ChunkBytes;
    }

    /// Copies a block into the current chunk, which must have room for it (Fits)
    template <typename Block>
    const Block* Place(const void* bytes) {
        std::byte* const at = current->bytes.data() + current->used;
        current->used += Padded<Block>();
        return static_cast<const Block*>(std::memcpy(at, bytes, sizeof(Block)));
    }

    /// Moves to an empty chunk. The blocks of the previous one stay readable until the next call,
    /// longer with a lease.
    void NextChunk() {
        for (const std::shared_ptr<Chunk>& chunk : chunks) {
            // The current chunk counts two owners, a leased one at least two
            if (chunk.use_count() == 1) {
                // Pairs with the release of the last lease on another thread
                std::atomic_thread_fence(std::memory_order_acquire);
                chunk->used = 0;
                current = chunk;
                return;
            }
        }
        chunks.push_back(std::make_shared<Chunk>());
        current = chunks.back();
    }

    Lease CurrentLease() const {
        return current;
    }

    std::size_t NumChunks() const {
        return chunks.size();
    }

private:
    struct Chunk {
        alignas(64) std::array<std::byte, ChunkBytes> bytes;
        std::size_t used = 0;
    };

    template <typename Block>
    static constexpr std::size_t Padded() {
        static_assert(alignof(Block) <= Alignment);
        return (sizeof(Block) + Alignment - 1) & ~(Alignment - 1);
    }

    std::vector<std::shared_ptr<Chunk>> chunks;
    std::shared_ptr<Chunk> current;
};

} // namespace VideoCommon::IR
