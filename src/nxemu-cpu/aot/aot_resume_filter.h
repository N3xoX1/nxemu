// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace NxCpu::Aot {

// Tells without a lock that a guest address is no resume site. Never wrong when it says so; the
// other answer needs a lookup. Large games have more than 100,000 sites: two bits of one word per
// site keep wrong hits near 10 % at 200,000 sites, for one load. Sites are only removed all together.
class ResumeFilter {
public:
    void Insert(uint64_t pc) noexcept {
        const Slot slot = Find(pc);
        m_words[slot.word].fetch_or(slot.bits, std::memory_order_release);
    }

    bool MayContain(uint64_t pc) const noexcept {
        const Slot slot = Find(pc);
        return (m_words[slot.word].load(std::memory_order_acquire) & slot.bits) == slot.bits;
    }

    void Clear() noexcept {
        for (size_t i = 0; i < kWords; ++i) m_words[i].store(0, std::memory_order_relaxed);
    }

private:
    static constexpr int kWordBits = 14;
    static constexpr size_t kWords = size_t{1} << kWordBits;  // 128 KiB

    struct Slot {
        size_t word;
        uint64_t bits;
    };
    // The high bits of the product depend on every bit of the address
    static Slot Find(uint64_t pc) noexcept {
        const uint64_t hash = (pc >> 2) * 0x9E3779B97F4A7C15ull;
        return {static_cast<size_t>(hash >> (64 - kWordBits)),
                uint64_t{1} << (hash >> 44 & 63) | uint64_t{1} << (hash >> 38 & 63)};
    }

    std::unique_ptr<std::atomic<uint64_t>[]> m_words = std::make_unique<std::atomic<uint64_t>[]>(kWords);
};

}  // namespace NxCpu::Aot
