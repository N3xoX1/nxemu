// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// How blocks go from one thread to another: as words in a stream, into a copy the receiver keeps.
// The blocks made of parts only send the parts that changed, the others are small or change
// rarely and are sent whole.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "yuzu_video_core/ir/ir_types.h"

namespace VideoCommon::IR {

/// Made of 32 parts, see RegisterUse
template <typename Block>
inline constexpr bool HasParts =
    std::is_same_v<Block, VertexBuffersBlock> || std::is_same_v<Block, VertexInputBlock>;

constexpr std::size_t BufferWords = 5;    ///< the address, the size and the stride
constexpr std::size_t AttributeWords = 3; ///< the attribute and the divisor of its buffer

/// The most words WriteBlock and WriteParts write for this block
template <typename Block>
constexpr std::size_t MaxBlockWords() {
    if constexpr (std::is_same_v<Block, VertexBuffersBlock>) {
        return 1 + VertexBuffersBlock::Count * BufferWords;
    } else if constexpr (std::is_same_v<Block, VertexInputBlock>) {
        return 2 + VertexInputBlock::Count * AttributeWords;
    } else {
        return sizeof(Block) / 4;
    }
}

/// These return where the next words go, or are

template <typename Block>
std::uint32_t* WriteBlock(const Block& block, std::uint32_t* words) {
    static_assert(IsBlock<Block> && !HasParts<Block>);
    std::memcpy(words, &block, sizeof(Block));
    return words + sizeof(Block) / 4;
}

inline std::uint32_t* WriteParts(const VertexBuffersBlock& block, std::uint32_t parts,
                                 std::uint32_t* words) {
    *words++ = parts;
    for (; parts != 0; parts &= parts - 1) {
        std::memcpy(words, &block.buffers[static_cast<std::size_t>(std::countr_zero(parts))],
                    BufferWords * 4);
        words += BufferWords;
    }
    return words;
}

inline std::uint32_t* WriteParts(const VertexInputBlock& block, std::uint32_t parts,
                                 std::uint32_t* words) {
    *words++ = parts;
    *words++ = block.instanced_mask;
    for (; parts != 0; parts &= parts - 1) {
        const std::size_t i = static_cast<std::size_t>(std::countr_zero(parts));
        std::memcpy(words, &block.attributes[i], sizeof(block.attributes[i]));
        words[2] = block.divisors[i];
        words += AttributeWords;
    }
    return words;
}

template <typename Block>
const std::uint32_t* ReadBlock(Block& block, const std::uint32_t* words) {
    static_assert(IsBlock<Block> && !HasParts<Block>);
    std::memcpy(&block, words, sizeof(Block));
    return words + sizeof(Block) / 4;
}

inline const std::uint32_t* ReadBlock(VertexBuffersBlock& block, const std::uint32_t* words) {
    static_assert(offsetof(VertexBuffersBlock::Buffer, pad) == BufferWords * 4);
    for (std::uint32_t parts = *words++; parts != 0; parts &= parts - 1) {
        std::memcpy(&block.buffers[static_cast<std::size_t>(std::countr_zero(parts))], words,
                    BufferWords * 4);
        words += BufferWords;
    }
    return words;
}

inline const std::uint32_t* ReadBlock(VertexInputBlock& block, const std::uint32_t* words) {
    static_assert(sizeof(VertexInputBlock::Attribute) == (AttributeWords - 1) * 4);
    std::uint32_t parts = *words++;
    block.instanced_mask = *words++;
    for (; parts != 0; parts &= parts - 1) {
        const std::size_t i = static_cast<std::size_t>(std::countr_zero(parts));
        std::memcpy(&block.attributes[i], words, sizeof(block.attributes[i]));
        block.divisors[i] = words[2];
        words += AttributeWords;
    }
    return words;
}

} // namespace VideoCommon::IR
