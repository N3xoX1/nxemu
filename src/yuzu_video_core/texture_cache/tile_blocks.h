// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

namespace VideoCommon {

/// Cuts blocks of memory into tiles, for hosts where a page is a place in a heap.
class TileBlocks {
public:
    static constexpr uint32_t TILES_PER_BLOCK = 64;

    /// Tiles in a row of the same block
    struct Run {
        uint32_t block = 0;
        uint32_t first = 0;
        /// 0 for no memory
        uint32_t count = 0;

        [[nodiscard]] explicit operator bool() const noexcept {
            return count != 0;
        }
    };

    /// Nothing when no block has room: AddBlock makes some
    [[nodiscard]] std::optional<Run> Allocate(uint32_t count) {
        if (count == 0 || count > TILES_PER_BLOCK) {
            return std::nullopt;
        }
        for (uint32_t block = 0; block < blocks.size(); ++block) {
            if (!blocks[block].exists || std::popcount(blocks[block].used) + count > TILES_PER_BLOCK) {
                continue;
            }
            for (uint32_t first = 0; first + count <= TILES_PER_BLOCK; ++first) {
                const uint64_t mask = MaskOf(first, count);
                if ((blocks[block].used & mask) == 0) {
                    blocks[block].used |= mask;
                    return Run{block, first, count};
                }
            }
        }
        return std::nullopt;
    }

    /// Returns true when the block has no tile left
    bool Free(const Run& run) {
        blocks[run.block].used &= ~MaskOf(run.first, run.count);
        return blocks[run.block].used == 0;
    }

    /// Returns the number of the new block. The numbers of removed blocks are used again.
    [[nodiscard]] uint32_t AddBlock() {
        std::vector<Block>::iterator it = std::ranges::find(blocks, false, &Block::exists);
        if (it == blocks.end()) {
            it = blocks.insert(it, Block{});
        }
        *it = {.used = 0, .exists = true};
        return static_cast<uint32_t>(it - blocks.begin());
    }

    void RemoveBlock(uint32_t block) {
        blocks[block] = {};
    }

    [[nodiscard]] uint32_t NumEmpty() const {
        return static_cast<uint32_t>(std::ranges::count_if(
            blocks, [](const Block& block) { return block.exists && block.used == 0; }));
    }

private:
    struct Block {
        uint64_t used = 0;
        bool exists = false;
    };

    [[nodiscard]] static constexpr uint64_t MaskOf(uint32_t first, uint32_t count) noexcept {
        return (~uint64_t{0} >> (TILES_PER_BLOCK - count)) << first;
    }

    std::vector<Block> blocks;
};

} // namespace VideoCommon
