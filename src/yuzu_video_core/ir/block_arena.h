// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Storage of the GPU IR blocks: a block is written once and never changes, so a draw can be read
// by another thread after the frontend moved on to the next state.
//
// Blocks are placed one after the other in a chunk. When it is full the owner moves to another
// one, and copies the blocks that are still current there: all the blocks of a draw are then in
// one chunk, and holding the lease of that chunk keeps them. A chunk nobody leases is reused, so
// a consumer that draws at once (no lease) only ever uses two of them.
//
// A chunk can also be handed to another thread through a queue that holds plain words: HandOver()
// keeps it until that thread takes its lease with TakeOver().

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace VideoCommon::IR {

class BlockArena {
public:
    static constexpr std::size_t ChunkBytes = 32 * 1024;
    static constexpr std::size_t Alignment = 16;

    /// Keeps the blocks of a chunk as they are. Taken on the thread that owns the arena, can be
    /// released on any thread.
    using Lease = std::shared_ptr<const void>;

    class Chunk : public std::enable_shared_from_this<Chunk> {
    private:
        friend class BlockArena;
        alignas(64) std::array<std::byte, ChunkBytes> bytes;
        std::size_t used = 0;
        std::atomic<bool> handed_over{false};
    };

    BlockArena() {
        chunks.push_back(std::make_shared<Chunk>());
        current = chunks.back();
    }

    /// Bytes a block takes in a chunk
    template <typename Block>
    static constexpr std::size_t Padded() {
        static_assert(alignof(Block) <= Alignment);
        return (sizeof(Block) + Alignment - 1) & ~(Alignment - 1);
    }

    bool Fits(std::size_t bytes) const {
        return current->used + bytes <= ChunkBytes;
    }
    template <typename Block>
    bool Fits() const {
        return Fits(Padded<Block>());
    }

    /// Where the next block goes: it can be written there, then Commit() keeps it
    template <typename Block>
    Block* Next() {
        return reinterpret_cast<Block*>(current->bytes.data() + current->used);
    }
    /// Returns the offset of the block in its chunk
    template <typename Block>
    std::uint32_t Commit() {
        const std::size_t offset = current->used;
        current->used += Padded<Block>();
        return static_cast<std::uint32_t>(offset);
    }

    /// Copies a block into the current chunk, which must have room for it (Fits)
    template <typename Block>
    const Block* Place(const Block& block) {
        Block* const place = Next<Block>();
        std::memcpy(place, &block, sizeof(Block));
        Commit<Block>();
        return place;
    }

    /// The current chunk, for the thread that calls TakeOver() on it
    Chunk* HandOver() {
        current->handed_over.store(true, std::memory_order_relaxed);
        return current.get();
    }
    static Lease TakeOver(Chunk* chunk) {
        Lease lease = chunk->shared_from_this();
        // The owner sees the lease once it sees this
        chunk->handed_over.store(false, std::memory_order_release);
        return lease;
    }
    template <typename Block>
    static const Block* At(const Chunk* chunk, std::size_t offset) {
        return reinterpret_cast<const Block*>(chunk->bytes.data() + offset);
    }

    /// Moves to an empty chunk. The blocks of the previous one stay readable until the next call,
    /// longer with a lease.
    void NextChunk() {
        for (const std::shared_ptr<Chunk>& chunk : chunks) {
            // The current chunk counts two owners, a leased one at least two
            if (!chunk->handed_over.load(std::memory_order_acquire) && chunk.use_count() == 1) {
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
    std::vector<std::shared_ptr<Chunk>> chunks;
    std::shared_ptr<Chunk> current;
};

} // namespace VideoCommon::IR
