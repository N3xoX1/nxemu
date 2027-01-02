// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <unordered_map>

#include "yuzu_video_core/address_types.h"

namespace VideoCommon {

/// Finds the large ranges that the GPU writes again and again and the guest CPU never looks at.
/// Copying them to guest memory each time is a waste: their pages are read protected instead, and
/// the first access copies them. That access waits for the GPU, so a range is watched first: its
/// pages are protected while its copies go on, and an access only opens them. A range that was
/// accessed is copied each time again for a while. When the watch missed the access, the next one
/// is long enough to see it: a game that reads now and then waits once.
///
/// The owner locks. Only MayDefer can be called without the lock.
class DeferredReadbacks {
public:
    static constexpr uint64_t DEVICE_ADDRESS_BITS = 34;
    static constexpr uint64_t BLOCK_BITS = 16;
    static constexpr uint64_t BLOCK_SIZE = 1ULL << BLOCK_BITS;
    /// Smaller copies cost less than the wait of a wrong guess
    static constexpr uint64_t MIN_COPY_SIZE = 256 * 1024;
    /// Frames with a copy before a block is watched, then before it is deferred, and the longest pause
    /// between them
    static constexpr uint32_t MIN_REPEATS = 8;
    static constexpr uint32_t WATCH_REPEATS = 120;
    static constexpr uint64_t MAX_PAUSE = 8;
    /// The longest watch of a range whose access was missed. Rarer waits cost less than the copies.
    static constexpr uint32_t MAX_WATCH_REPEATS = 1800;
    /// Frames before a range that was accessed can be watched again, doubled by each access
    static constexpr uint64_t RETRY_FRAMES = 600;
    static constexpr uint32_t MAX_RETRY_SHIFT = 8;

    enum class Action {
        Copy,   ///< Copy the block
        Watch,  ///< Copy the block, and protect it
        Defer,  ///< The block is protected already, do not copy it anymore
        Keep,   ///< Same, for a block deferred before
        Resume, ///< Copy the block, and remove its protection
    };

    /// The GPU wrote the block and the guest was told
    [[nodiscard]] Action OnCommit(uint64_t index) {
        Block& block = blocks[index];
        if (block.accessed) {
            LearnWatch(block);
            Release(index, block);
            return Action::Resume;
        }
        if (block.state == State::Deferred) {
            return Action::Keep;
        }
        if (block.last_frame != frame) {
            block.repeats = frame - block.last_frame <= MAX_PAUSE ? block.repeats + 1 : 1;
            block.last_frame = frame;
        }
        if (block.state == State::Watched) {
            if (block.repeats <= block.watch_repeats) {
                return Action::Copy;
            }
            block.state = State::Deferred;
            return Action::Defer;
        }
        if (block.repeats <= MIN_REPEATS || frame < block.retry_frame) {
            return Action::Copy;
        }
        block.state = State::Watched;
        block.repeats = 0;
        block.watch_frame = frame;
        Probe(index).fetch_or(ProbeBit(index), std::memory_order_release);
        ++num_protected;
        return Action::Watch;
    }

    /// False when no block of the range is watched or deferred
    [[nodiscard]] bool MayDefer(DAddr addr, uint64_t size) const noexcept {
        const uint64_t last = LastBlock(addr, size);
        for (uint64_t index = addr >> BLOCK_BITS; index <= last; ++index) {
            if ((Probe(index).load(std::memory_order_acquire) & ProbeBit(index)) != 0) {
                return true;
            }
        }
        return false;
    }

    /// The caller copied parts of the range by itself: open its blocks at their next commit
    void MarkAccessed(DAddr addr, uint64_t size) {
        ForEachProtected(addr, size, [](uint64_t, Block& block) { block.accessed = true; });
    }

    /// The guest accesses the range. Calls func(address, size) for each run of blocks to copy and to
    /// open. They can reach further than the range: a guest reading a large one gets it in few calls.
    /// Blocks that are only watched are for OpenWatched.
    template <typename Func>
    void Take(DAddr addr, uint64_t size, Func&& func) {
        TakeAround(addr, size, State::Deferred, func);
    }

    /// Same, for the watched blocks: guest memory has their data, they only have to be opened
    template <typename Func>
    void OpenWatched(DAddr addr, uint64_t size, Func&& func) {
        TakeAround(addr, size, State::Watched, func);
    }

    /// The guest unmaps the range. Calls copy or open for the blocks of the range only.
    template <typename Copy, typename Open>
    void Drop(DAddr addr, uint64_t size, Copy&& copy, Open&& open) {
        TakeExact(addr, size, State::Deferred, copy, false);
        TakeExact(addr, size, State::Watched, open, false);
    }

    // A device remap discards the old backing. Never record GPU work on the mapping
    // thread. Keep protection for dirty neighbours of a partial block until they are
    // read or the next full copy takes over. No new write to that block can be deferred.
    template <typename Open>
    void Remap(DAddr addr, uint64_t size, Open&& open) {
        if (size == 0 || num_protected == 0) {
            return;
        }
        ForEachProtected(addr, size, [&](uint64_t index, Block& block) {
            const DAddr start = index << BLOCK_BITS;
            if (block.state == State::Deferred && (start < addr || start + BLOCK_SIZE > addr + size)) {
                block.accessed = true;
                return;
            }
            open(start, BLOCK_SIZE);
            Release(index, block);
        });
    }

    void TickFrame() {
        ++frame;
        if (frame % PRUNE_FRAMES == 0) {
            std::erase_if(blocks, [this](const auto& entry) {
                const Block& block = entry.second;
                return block.state == State::Open && frame - block.last_frame > PRUNE_FRAMES &&
                       frame >= block.retry_frame;
            });
        }
    }

    /// Blocks that are watched or deferred
    [[nodiscard]] size_t NumProtected() const noexcept {
        return num_protected;
    }

private:
    static constexpr uint64_t PRUNE_FRAMES = 1024;
    static constexpr uint64_t MIN_TAKE_SIZE = 1024 * 1024;
    static constexpr uint32_t MAX_TAKE_SHIFT = 4;
    static constexpr uint64_t MAX_BLOCKS = 1ULL << (DEVICE_ADDRESS_BITS - BLOCK_BITS);
    /// One bit per block
    static constexpr size_t PROBE_WORDS = MAX_BLOCKS / 64;

    enum class State : uint8_t {
        Open,
        Watched,  ///< Protected, and copied
        Deferred, ///< Protected, and only the GPU has the data
    };

    struct Block {
        uint64_t last_frame{};
        uint64_t retry_frame{};
        uint64_t watch_frame{};
        uint32_t repeats{};
        uint32_t watch_repeats{WATCH_REPEATS};
        uint8_t accesses{};
        State state{};
        bool accessed{}; ///< Since it is protected
    };

    [[nodiscard]] static uint64_t LastBlock(DAddr addr, uint64_t size) noexcept {
        return (addr + (size == 0 ? 0 : size - 1)) >> BLOCK_BITS;
    }

    [[nodiscard]] static uint64_t ProbeBit(uint64_t index) noexcept {
        return 1ULL << (index % 64);
    }
    [[nodiscard]] std::atomic<uint64_t>& Probe(uint64_t index) noexcept {
        return probes[index % MAX_BLOCKS / 64];
    }
    [[nodiscard]] const std::atomic<uint64_t>& Probe(uint64_t index) const noexcept {
        return probes[index % MAX_BLOCKS / 64];
    }

    template <typename Func>
    void TakeAround(DAddr addr, uint64_t size, State state, Func&& func) {
        bool found = false;
        ForEachProtected(addr, size, [&](uint64_t, Block& block) { found |= block.state == state; });
        if (!found) {
            return;
        }
        take_shift = frame - last_take <= MAX_PAUSE ? std::min(take_shift + 1, MAX_TAKE_SHIFT) : 0;
        last_take = frame;
        const uint64_t window = MIN_TAKE_SIZE << take_shift;
        const DAddr begin = addr & ~(window - 1);
        const DAddr end = (addr + size + window - 1) & ~(window - 1);
        TakeExact(begin, end - begin, state, func, true);
    }

    template <typename Func>
    void TakeExact(DAddr addr, uint64_t size, State state, Func&& func, bool accessed) {
        DAddr run_begin = 0;
        DAddr run_end = 0;
        const auto publish = [&] {
            if (run_begin == run_end) {
                return;
            }
            // Readers probe without the cache lock. Keep the whole run visible until the
            // callback has published guest memory, including when it has to wait for the GPU.
            func(run_begin, run_end - run_begin);
            for (DAddr current = run_begin; current < run_end; current += BLOCK_SIZE) {
                const uint64_t index = current >> BLOCK_BITS;
                Release(index, blocks.at(index));
            }
        };
        ForEachProtected(addr, size, [&](uint64_t index, Block& block) {
            if (block.state != state) {
                return;
            }
            if (accessed) {
                LearnWatch(block);
            }
            const DAddr block_addr = index << BLOCK_BITS;
            if (block_addr != run_end) {
                publish();
                run_begin = block_addr;
            }
            run_end = block_addr + BLOCK_SIZE;
        });
        publish();
    }

    template <typename Func>
    void ForEachProtected(DAddr addr, uint64_t size, Func&& func) {
        if (num_protected == 0) {
            return;
        }
        const uint64_t last = LastBlock(addr, size);
        for (uint64_t index = addr >> BLOCK_BITS; index <= last; ++index) {
            if ((Probe(index).load(std::memory_order_relaxed) & ProbeBit(index)) == 0) {
                continue;
            }
            const std::unordered_map<uint64_t, Block>::iterator it = blocks.find(index);
            if (it != blocks.end() && it->second.state != State::Open) {
                func(index, it->second);
            }
        }
    }

    /// The guest accesses the block. If it had to wait, the next watch lasts longer than it took.
    void LearnWatch(Block& block) const noexcept {
        const uint64_t unread = frame - block.watch_frame;
        if (block.state == State::Deferred && unread < MAX_WATCH_REPEATS) {
            const uint32_t learned = static_cast<uint32_t>(std::min<uint64_t>(unread * 2, MAX_WATCH_REPEATS));
            block.watch_repeats = std::max(block.watch_repeats, learned);
        }
    }

    void Release(uint64_t index, Block& block) {
        block.state = State::Open;
        block.accessed = false;
        block.repeats = 0;
        block.retry_frame = frame + (RETRY_FRAMES << block.accesses);
        block.accesses = static_cast<uint8_t>(std::min<uint32_t>(block.accesses + 1U, MAX_RETRY_SHIFT));
        --num_protected;
        Probe(index).fetch_and(~ProbeBit(index), std::memory_order_release);
    }

    std::unordered_map<uint64_t, Block> blocks;
    std::array<std::atomic<uint64_t>, PROBE_WORDS> probes{};
    size_t num_protected{};
    uint64_t frame = MAX_PAUSE + 1;
    uint64_t last_take{};
    uint32_t take_shift{};
};

} // namespace VideoCommon
