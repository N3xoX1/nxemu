// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Decode side of a frontend: turns its own state into GPU IR blocks and writes the ones that
// changed as words, for GraphicsState::Apply() on the GPU thread. How the words travel is the
// business of the frontend.

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <tuple>
#include <type_traits>
#include <utility>

#include "yuzu_video_core/ir/block_delta.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace VideoCommon::IR {

/// The words start with the kinds sent, then their StateChanges, then the words of each of them
/// (block_delta.h)
constexpr std::size_t BlockHeaderWords = 1 + sizeof(StateChanges) / 4;

/// Verify mode or a report: counts the blocks sent
void CountSentBlock(BlockKind kind);
extern const bool COLLECT_STATS;

/// What a frontend gives to make blocks from its state:
///   void Lower(Block&)                                         for each type of block, which comes
///                                                              filled with zeroes
///   uint32_t LowerParts(uint32_t parts, Block&, StateChanges&) for the ones made of parts, see
///                                                              HasParts. Returns the changed ones.
///   bool StaysOff(const Block&)                                an unused block that is not worth
///                                                              making again to compare it
template <typename T>
concept Lowering = requires(T& source, RasterBlock& raster, VertexBuffersBlock& buffers,
                            StateChanges& changes, const TransformFeedbackBlock& feedback) {
    source.Lower(raster);
    { source.LowerParts(std::uint32_t{}, buffers, changes) } -> std::same_as<std::uint32_t>;
    { source.StaysOff(feedback) } -> std::same_as<bool>;
};

class BlockSender {
public:
    /// The most words Send() writes for these kinds
    static constexpr std::size_t MaxWords(KindMask build) {
        std::size_t words = BlockHeaderWords;
        for (unsigned kinds = build; kinds != 0; kinds &= kinds - 1) {
            words += KIND_MAX_WORDS[static_cast<std::size_t>(std::countr_zero(kinds))];
        }
        return words;
    }

    /// Makes the kinds of `build` again and writes the ones that changed. Returns the end of the
    /// words, or `words` when none did.
    /// @param written The vertex buffers and attributes that may have changed since the last call
    template <Lowering Source>
    std::uint32_t* Send(Source&& source, KindMask build, RegisterUse written,
                        std::uint32_t* words) {
        std::uint32_t* next = words + BlockHeaderWords;
        StateChanges changes{};
        std::uint32_t sent = 0;
        const auto send = [&]<std::size_t Kind>() {
            using Block = std::tuple_element_t<Kind, BlockTypes>;
            std::uint32_t* const end = SendBlock<Block, Kind>(source, written, changes, next);
            sent |= end != next ? 1U << Kind : 0U;
            next = end;
        };
        [&]<std::size_t... Kinds>(std::index_sequence<Kinds...>) {
            (((build >> Kinds & 1) != 0 ? send.template operator()<Kinds>() : void()), ...);
        }(std::make_index_sequence<NumBlockKinds>{});
        if (sent == 0) {
            return words;
        }
        words[0] = sent;
        std::memcpy(words + 1, &changes, sizeof(changes));
        return next;
    }

    /// The next Send() writes whole blocks (e.g. capture restore)
    void Reset() {
        valid = 0;
    }

private:
    static constexpr std::array<std::size_t, NumBlockKinds> KIND_MAX_WORDS =
        []<typename... Blocks>(const std::tuple<Blocks...>*) {
            return std::array<std::size_t, NumBlockKinds>{MaxBlockWords<Blocks>()...};
        }(static_cast<const BlockTypes*>(nullptr));

    template <typename Block, std::size_t Kind, typename Source>
    std::uint32_t* SendBlock(Source& source, RegisterUse written, StateChanges& changes,
                             std::uint32_t* words) {
        constexpr KindMask bit = KindBit(static_cast<BlockKind>(Kind));
        const bool first = (valid & bit) == 0;
        Block& sent = std::get<Block>(blocks);
        if constexpr (HasParts<Block>) {
            // The blocks that change most often, and few of their parts do
            const std::uint32_t parts = std::is_same_v<Block, VertexBuffersBlock>
                                            ? BuffersOf(written)
                                            : AttributesOf(written);
            std::uint32_t changed = source.LowerParts(first ? ~0U : parts, sent, changes);
            if (first) {
                changed = ~0U;
            } else if (changed == 0) {
                return words;
            }
            words = WriteParts(sent, changed, words);
        } else {
            if (!first && source.StaysOff(sent)) {
                return words;
            }
            Block block;
            std::memset(&block, 0, sizeof(block));
            source.Lower(block);
            if (!first) {
                if (std::memcmp(&block, &sent, sizeof(Block)) == 0) {
                    return words;
                }
                changes.Add(ChangesBetween(sent, block));
            }
            std::memcpy(&sent, &block, sizeof(Block));
            words = WriteBlock(block, words);
        }
        if (first) {
            changes.Add(AllChanges(static_cast<BlockKind>(Kind)));
            valid |= bit;
        }
        if (COLLECT_STATS) [[unlikely]] {
            CountSentBlock(static_cast<BlockKind>(Kind));
        }
        return words;
    }

    /// The blocks sent last
    BlockTypes blocks{};
    /// Kinds sent since the last Reset()
    KindMask valid = 0;
};

} // namespace VideoCommon::IR
