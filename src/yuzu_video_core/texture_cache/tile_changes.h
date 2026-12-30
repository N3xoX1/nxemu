// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "yuzu_video_core/texture_cache/image_tiles.h"

namespace VideoCommon {

/// Orders the changes of the memory of image tiles with the submissions of the host.
///
/// The host changes this memory between two submissions, not between two commands. So a new tile
/// gets its memory before the submission that is being recorded, and a tile that goes away loses it
/// before the next one: the commands recorded before can still read it. The memory itself is free
/// once the GPU is done with the submission that follows the change.
template <class Image, class Memory>
class TileChanges {
public:
    struct Change {
        Image image{};
        uint32_t index{};
        ImageTile tile{};
        /// Of the tile, or what it had before when `is_mapped` is false
        Memory memory{};
        bool is_mapped{};
    };

    /// The memory of a tile that did not lose it yet, to keep it
    [[nodiscard]] std::optional<Memory> TakeBack(Image image, uint32_t index) {
        std::scoped_lock lock{mutex};
        const auto it = std::ranges::find_if(removed, [&](const Removal& removal) {
            return removal.change.image == image && removal.change.index == index;
        });
        if (it == removed.end()) {
            return std::nullopt;
        }
        const Memory memory = it->change.memory;
        removed.erase(it);
        return memory;
    }

    void Map(Image image, uint32_t index, const ImageTile& tile, Memory memory) {
        std::scoped_lock lock{mutex};
        added.push_back({image, index, tile, memory, true});
    }

    /// `tick` is the submission being recorded
    void Unmap(Image image, uint32_t index, const ImageTile& tile, Memory memory, uint64_t tick) {
        std::scoped_lock lock{mutex};
        removed.push_back({{image, index, tile, memory, false}, tick});
    }

    /// The image is destroyed once the GPU is done with it, and loses all its memory
    void Forget(Image image, std::span<const Memory> memories, uint64_t tick) {
        std::scoped_lock lock{mutex};
        std::erase_if(added, [image](const Change& change) { return change.image == image; });
        std::erase_if(removed, [&](const Removal& removal) {
            if (removal.change.image != image) {
                return false;
            }
            retired.push_back({removal.change.memory, tick});
            return true;
        });
        for (const Memory& memory : memories) {
            retired.push_back({memory, tick});
        }
    }

    /// What to change before the submission `tick`, whose commands are all recorded
    [[nodiscard]] std::vector<Change> Take(uint64_t tick) {
        std::scoped_lock lock{mutex};
        std::vector<Change> changes;
        std::erase_if(removed, [&](const Removal& removal) {
            if (removal.tick >= tick) {
                return false;
            }
            changes.push_back(removal.change);
            retired.push_back({removal.change.memory, tick});
            return true;
        });
        changes.insert(changes.end(), added.begin(), added.end());
        added.clear();
        return changes;
    }

    /// Calls free(memory) for the memory no submission uses any more
    template <typename IsFree, typename Free>
    void Reclaim(IsFree&& is_free, Free&& free) {
        std::scoped_lock lock{mutex};
        while (!retired.empty() && is_free(retired.front().tick)) {
            free(retired.front().memory);
            retired.pop_front();
        }
    }

private:
    struct Removal {
        Change change;
        uint64_t tick;
    };
    struct Retired {
        Memory memory;
        uint64_t tick;
    };

    std::mutex mutex;
    std::vector<Change> added;
    std::vector<Removal> removed;
    /// Ticks never go down
    std::deque<Retired> retired;
};

} // namespace VideoCommon
