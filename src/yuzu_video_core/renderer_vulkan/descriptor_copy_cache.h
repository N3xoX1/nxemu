// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>

namespace Vulkan {

// Worker-only snapshots of immutable sets from the same submission. Never
// retain a source across ticks: its allocator may then recycle the set.
template <typename Set, size_t Slots = 16, size_t MaxEntryBytes = 65536> class DescriptorCopyCache {
public:
    struct Source {
        Set set;
        uint32_t binding;
    };

    void Begin(uint64_t tick_) {
        if (tick == tick_) {
            return;
        }
        tick = tick_;
        active_count = 0;
        next = 0;
    }

    [[nodiscard]] static uint64_t Hash(std::span<const std::byte> bytes) noexcept {
        // Fast portable 64-bit word mixer to reject non-matching descriptor payloads before memcmp.
        constexpr uint64_t kMul1 = 0x9E3779B97F4A7C15ULL;
        constexpr uint64_t kMul2 = 0xBF58476D1CE4E5B9ULL;
        const std::byte* p = bytes.data();
        size_t n = bytes.size();
        uint64_t h1 = n * kMul1;
        uint64_t h2 = kMul2;
        while (n >= 16) {
            uint64_t w0, w1;
            std::memcpy(&w0, p, 8);
            std::memcpy(&w1, p + 8, 8);
            h1 = (h1 ^ w0) * kMul1;
            h2 = (h2 ^ w1) * kMul2;
            p += 16;
            n -= 16;
        }
        if (n >= 8) {
            uint64_t w0;
            std::memcpy(&w0, p, 8);
            h1 = (h1 ^ w0) * kMul1;
            p += 8;
            n -= 8;
        }
        if (n != 0) {
            uint64_t tail = 0;
            std::memcpy(&tail, p, n);
            h2 = (h2 ^ tail) * kMul2;
        }
        uint64_t h = h1 ^ (h2 >> 29) ^ (h2 << 35);
        h ^= h >> 30;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 27;
        return h;
    }

    std::optional<Source> Find(uint32_t type, std::span<const std::byte> bytes,
                               uint64_t hash) const {
        if (bytes.empty() || active_count == 0) {
            return std::nullopt;
        }
        for (size_t i = 0; i < active_count; ++i) {
            const Entry& entry = entries[i];
            if (entry.hash == hash && entry.size == bytes.size() && entry.type == type &&
                std::memcmp(entry.data.get(), bytes.data(), bytes.size()) == 0) {
                return entry.source;
            }
        }
        return std::nullopt;
    }

    std::optional<Source> Find(uint32_t type, std::span<const std::byte> bytes) const {
        if (bytes.empty() || active_count == 0) {
            return std::nullopt;
        }
        return Find(type, bytes, Hash(bytes));
    }

    void Store(uint32_t type, std::span<const std::byte> bytes, uint64_t hash, Source source) {
        if (bytes.empty() || bytes.size() > MaxEntryBytes) {
            return;
        }
        Entry& entry = entries[next];
        if (entry.capacity < bytes.size()) {
            entry.data = std::make_unique<std::byte[]>(bytes.size());
            entry.capacity = bytes.size();
        }
        std::memcpy(entry.data.get(), bytes.data(), bytes.size());
        entry.size = bytes.size();
        entry.hash = hash;
        entry.type = type;
        entry.source = source;
        next = (next + 1) % Slots;
        if (active_count < Slots) {
            ++active_count;
        }
    }

    void Store(uint32_t type, std::span<const std::byte> bytes, Source source) {
        if (bytes.empty() || bytes.size() > MaxEntryBytes) {
            return;
        }
        Store(type, bytes, Hash(bytes), source);
    }

private:
    struct Entry {
        std::unique_ptr<std::byte[]> data;
        size_t size{};
        size_t capacity{};
        uint64_t hash{};
        uint32_t type{};
        Source source{};
    };
    std::array<Entry, Slots> entries;
    uint64_t tick{};
    size_t next{};
    size_t active_count{};
};
} // namespace Vulkan
