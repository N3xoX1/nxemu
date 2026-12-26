// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/cache_types.h"

namespace VideoCommon {

// Conservative presence filter, not a dirty-memory tracker. Bits are never cleared:
// deletion, remapping and address reuse can only produce extra cache consultations.
// Register each resource before publishing it in the cache's lookup tables.
template <unsigned AddressBits = 34, unsigned PageBits = 16>
class FlushRegionCacheFilter {
    static_assert(PageBits < AddressBits && AddressBits < 64);
    static constexpr uint64_t AddressLimit = uint64_t{1} << AddressBits;
    static constexpr size_t WordCount = ((AddressLimit >> PageBits) + 63) / 64;
    static constexpr std::array Types{CacheType::TextureCache, CacheType::QueryCache,
                                      CacheType::BufferCache, CacheType::ShaderCache};

public:
    void Register(DAddr addr, uint64_t size, CacheType types) noexcept {
        if (size == 0) {
            return;
        }
        if (addr >= AddressLimit || size > AddressLimit - addr) {
            // An invalid/unsupported registration must not leave a false negative.
            unbounded.fetch_or(static_cast<uint32_t>(types), std::memory_order_release);
            return;
        }
        const uint64_t first = addr >> PageBits;
        const uint64_t last = (addr + size - 1) >> PageBits;
        for (size_t cache = 0; cache < Types.size(); ++cache) {
            if (False(types & Types[cache])) {
                continue;
            }
            for (uint64_t page = first; page <= last;) {
                const unsigned begin = static_cast<unsigned>(page & 63);
                const uint64_t word = page >> 6;
                const unsigned end = static_cast<unsigned>(
                    (last >> 6) == word ? (last & 63) + 1 : 64);
                const uint64_t mask = (~uint64_t{0} << begin) &
                                 (end == 64 ? ~uint64_t{0} : (uint64_t{1} << end) - 1);
                pages[cache][word].fetch_or(mask, std::memory_order_release);
                page = (word + 1) << 6;
            }
        }
    }

    [[nodiscard]] CacheType Filter(DAddr addr, uint64_t size, CacheType requested) const noexcept {
        if (size == 0) {
            return CacheType::None;
        }
        if (addr >= AddressLimit || size > AddressLimit - addr) {
            return requested;
        }
        const CacheType fallback = static_cast<CacheType>(unbounded.load(std::memory_order_acquire));
        const uint64_t first = addr >> PageBits;
        const uint64_t last = (addr + size - 1) >> PageBits;
        for (size_t cache = 0; cache < Types.size(); ++cache) {
            if (False(requested & Types[cache]) || True(fallback & Types[cache])) {
                continue;
            }
            bool present = false;
            for (uint64_t page = first; page <= last; ++page) {
                if ((pages[cache][page >> 6].load(std::memory_order_acquire) &
                     (uint64_t{1} << (page & 63))) != 0) {
                    present = true;
                    break;
                }
            }
            if (!present) {
                requested &= ~Types[cache];
            }
        }
        return requested;
    }

private:
    std::array<std::array<std::atomic<uint64_t>, WordCount>, Types.size()> pages{};
    std::atomic<uint32_t> unbounded{};
};

} // namespace VideoCommon
