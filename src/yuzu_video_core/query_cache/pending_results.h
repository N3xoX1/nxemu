// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon {

class PendingResults {
public:
    void Add(DAddr addr, uint64_t size, uint32_t location, bool skips_write_when_replaced) {
        const uint16_t mask = size >= TIMESTAMPED_RESULT_SIZE
                             ? 0xFFFFU
                             : static_cast<uint16_t>((1U << size) - 1U);
        results.emplace(addr, Result{location, size, mask, skips_write_when_replaced});
    }

    void Completed(DAddr addr, uint32_t location) {
        if (const Map::iterator it = Find(addr, location); it != results.end()) {
            results.erase(it);
        }
    }

    void Replaced(DAddr addr, uint32_t location) {
        // An ordinary report still writes when its fence signals, possibly past a shorter one
        if (const Map::iterator it = Find(addr, location);
            it != results.end() && it->second.skips_write_when_replaced) {
            results.erase(it);
        }
    }

    void Cancel(DAddr addr, uint32_t location) {
        if (const Map::iterator it = Find(addr, location); it != results.end()) {
            results.erase(it);
        }
    }

    /// Clears bytes overlapping `[write_addr, write_addr + write_size)` from this pending entry,
    /// erasing it once no pending bytes remain.
    void MaskBytes(DAddr addr, uint32_t location, DAddr write_addr, uint64_t write_size) {
        const Map::iterator it = Find(addr, location);
        if (it == results.end() || write_size == 0) {
            return;
        }
        const uint16_t ov_mask = OverlapMask(it->first, it->second.size, write_addr, write_size);
        it->second.remaining_mask = static_cast<uint16_t>(it->second.remaining_mask & ~ov_mask);
        if (it->second.remaining_mask == 0) {
            results.erase(it);
        }
    }

    /// Calls func(address, size, location) for each result in the range, oldest first when several
    /// start at the same address.
    template <typename Func>
    void ForEach(DAddr addr, uint64_t size, Func&& func) const {
        const DAddr begin = addr >= TIMESTAMPED_RESULT_SIZE - 1
                                ? addr - (TIMESTAMPED_RESULT_SIZE - 1)
                                : 0;
        for (Map::const_iterator it = results.lower_bound(begin);
             it != results.end() && it->first < addr + size; ++it) {
            if ((it->second.remaining_mask &
                 OverlapMask(it->first, it->second.size, addr, size)) != 0) {
                func(it->first, it->second.size, it->second.location);
            }
        }
    }

    [[nodiscard]] bool Any(DAddr addr, uint64_t size) const {
        if (size == 0) {
            return false;
        }
        const DAddr begin = addr >= TIMESTAMPED_RESULT_SIZE - 1
                                ? addr - (TIMESTAMPED_RESULT_SIZE - 1)
                                : 0;
        for (Map::const_iterator it = results.lower_bound(begin);
             it != results.end() && it->first < addr + size; ++it) {
            if ((it->second.remaining_mask &
                 OverlapMask(it->first, it->second.size, addr, size)) != 0) {
                return true;
            }
        }
        return false;
    }

private:
    static constexpr uint64_t TIMESTAMPED_RESULT_SIZE = 16;

    static uint16_t OverlapMask(DAddr entry_addr, uint64_t entry_size, DAddr range_addr, uint64_t range_size) {
        const uint64_t entry_end = entry_addr + entry_size;
        const uint64_t range_end = range_addr + range_size;
        if (entry_addr >= range_end || range_addr >= entry_end) {
            return 0;
        }
        const uint64_t ov_begin = (range_addr > entry_addr ? range_addr : entry_addr) - entry_addr;
        const uint64_t ov_end = (range_end < entry_end ? range_end : entry_end) - entry_addr;
        const uint32_t count = static_cast<uint32_t>(ov_end - ov_begin);
        return static_cast<uint16_t>(
            ((count >= TIMESTAMPED_RESULT_SIZE ? 0xFFFFU : ((1U << count) - 1U)) << ov_begin) &
            0xFFFFU);
    }

    struct Result {
        uint32_t location;
        uint64_t size;
        uint16_t remaining_mask;
        bool skips_write_when_replaced;
    };
    using Map = std::multimap<DAddr, Result>;

    Map::iterator Find(DAddr addr, uint32_t location) {
        const auto [begin, end] = results.equal_range(addr);
        for (Map::iterator it = begin; it != end; ++it) {
            if (it->second.location == location) {
                return it;
            }
        }
        return results.end();
    }

    Map results;
};

} // namespace VideoCommon
