// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <vector>

#include <cstdint>

namespace VideoCommon {

/// Finds an element of a vector from its hash. Elements are only appended; after a removal the
/// index has to be rebuilt. The caller keeps the elements and compares their keys.
class ViewIndex {
public:
    static constexpr uint32_t NOT_FOUND = ~uint32_t{0};

    [[nodiscard]] static uint64_t Hash(uint32_t offset, uint32_t size, uint32_t format) noexcept {
        uint64_t hash = ((uint64_t{offset} << 32) | size) * 0x9E3779B97F4A7C15ULL;
        hash ^= (hash >> 32) ^ format;
        hash *= 0xD6E8FEB86659FD93ULL;
        return hash ^ (hash >> 32);
    }

    /// Position of the element with this hash that matches, or NOT_FOUND
    template <typename Matches>
    [[nodiscard]] uint32_t Find(uint64_t hash, Matches&& matches) const {
        if (slots.empty()) {
            return NOT_FOUND;
        }
        const size_t mask = slots.size() - 1;
        for (size_t slot = hash & mask; slots[slot] != 0; slot = (slot + 1) & mask) {
            const uint32_t position = slots[slot] - 1;
            if (matches(position)) {
                return position;
            }
        }
        return NOT_FOUND;
    }

    /// Makes room for one more element than count. hash_of gives the hash of a position.
    template <typename HashOf>
    void Reserve(size_t count, HashOf&& hash_of) {
        // At most half full, so that a search always ends on an empty slot
        if ((count + 1) * 2 > slots.size()) {
            Rebuild(count, hash_of);
        }
    }

    /// Adds an element. Room must have been reserved for it.
    void Insert(uint64_t hash, uint32_t position) noexcept {
        const size_t mask = slots.size() - 1;
        size_t slot = hash & mask;
        while (slots[slot] != 0) {
            slot = (slot + 1) & mask;
        }
        slots[slot] = position + 1;
    }

    /// Indexes the first count elements again
    template <typename HashOf>
    void Rebuild(size_t count, HashOf&& hash_of) {
        size_t capacity = MIN_SLOTS;
        while (capacity < (count + 1) * 2) {
            capacity *= 2;
        }
        slots.assign(capacity, 0);
        for (size_t position = 0; position < count; ++position) {
            Insert(hash_of(position), static_cast<uint32_t>(position));
        }
    }

private:
    static constexpr size_t MIN_SLOTS = 16;

    /// Position + 1 of an element, 0 when the slot is empty. Its size is a power of two.
    std::vector<uint32_t> slots;
};

} // namespace VideoCommon
