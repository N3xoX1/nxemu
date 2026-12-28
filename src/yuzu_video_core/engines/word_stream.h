// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

#include <cstdint>

namespace Tegra::Engines {

/// Words one thread queues for another. Writers reserve room once and then write through a
/// pointer, so a word costs a store and not a check of the capacity.
class WordStream {
public:
    const uint32_t* Data() const {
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
    uint32_t* Reserve(std::size_t count) {
        if (count > capacity - size) [[unlikely]] {
            Grow(size + count);
        }
        return words.get() + size;
    }
    void Commit(const uint32_t* end) {
        size = static_cast<std::size_t>(end - words.get());
    }

    /// A word already written
    uint32_t& operator[](std::size_t index) {
        return words[index];
    }

    template <typename... Words>
    void Push(Words... values) {
        uint32_t* out = Reserve(sizeof...(Words));
        ((*out++ = values), ...);
        size += sizeof...(Words);
    }
    void Append(std::span<const uint32_t> values) {
        std::memcpy(Reserve(values.size()), values.data(), values.size_bytes());
        size += values.size();
    }

    /// Appends an entry: a header with its kind and number of words, then a command
    template <typename Command>
    void PushCommand(uint32_t kind, const Command& command) {
        static_assert(std::is_trivially_copyable_v<Command> && sizeof(Command) % sizeof(uint32_t) == 0);
        constexpr std::size_t count = sizeof(Command) / sizeof(uint32_t);
        uint32_t* const out = Reserve(count + 1);
        out[0] = kind | static_cast<uint32_t>(count << 8);
        std::memcpy(out + 1, &command, sizeof(Command));
        Commit(out + 1 + count);
    }

    /// Makes room for this many words in all
    void Grow(std::size_t wanted) {
        if (wanted <= capacity) {
            return;
        }
        const std::size_t new_capacity = std::max(wanted, capacity * 2);
        std::unique_ptr<uint32_t[]> grown = std::make_unique_for_overwrite<uint32_t[]>(new_capacity);
        if (size != 0) {
            std::memcpy(grown.get(), words.get(), size * sizeof(uint32_t));
        }
        words = std::move(grown);
        capacity = new_capacity;
    }

private:
    std::unique_ptr<uint32_t[]> words;
    std::size_t size{};
    std::size_t capacity{};
};

/// Reads the command of a PushCommand entry, from the word after its header
template <typename Command>
Command ReadCommand(const uint32_t* words) {
    Command command;
    std::memcpy(&command, words, sizeof(Command));
    return command;
}

} // namespace Tegra::Engines
