// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

#include "yuzu_common/common_types.h"

namespace Tegra::Engines {

/// Words one thread queues for another. Writers reserve room once and then write through a
/// pointer, so a word costs a store and not a check of the capacity.
class WordStream {
public:
    const u32* Data() const {
        return words.get();
    }
    std::size_t Size() const {
        return size;
    }
    std::size_t Capacity() const {
        return capacity;
    }
    bool Empty() const {
        return size == 0;
    }
    void Clear() {
        size = 0;
    }

    /// Returns where to write the next words, with room for `count` of them. Commit() tells where
    /// the writes ended.
    u32* Reserve(std::size_t count) {
        if (count > capacity - size) [[unlikely]] {
            Grow(size + count);
        }
        return words.get() + size;
    }
    void Commit(const u32* end) {
        size = static_cast<std::size_t>(end - words.get());
    }

    /// A word already written
    u32& operator[](std::size_t index) {
        return words[index];
    }

    template <typename... Words>
    void Push(Words... values) {
        u32* out = Reserve(sizeof...(Words));
        ((*out++ = values), ...);
        size += sizeof...(Words);
    }
    void Append(std::span<const u32> values) {
        std::memcpy(Reserve(values.size()), values.data(), values.size_bytes());
        size += values.size();
    }

    /// Makes room for this many words in all
    void Grow(std::size_t wanted) {
        if (wanted <= capacity) {
            return;
        }
        const std::size_t new_capacity = std::max(wanted, capacity * 2);
        std::unique_ptr<u32[]> grown = std::make_unique_for_overwrite<u32[]>(new_capacity);
        if (size != 0) {
            std::memcpy(grown.get(), words.get(), size * sizeof(u32));
        }
        words = std::move(grown);
        capacity = new_capacity;
    }

private:
    std::unique_ptr<u32[]> words;
    std::size_t size{};
    std::size_t capacity{};
};

} // namespace Tegra::Engines
