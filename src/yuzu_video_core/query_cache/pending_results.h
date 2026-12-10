// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>

#include "yuzu_common/common_types.h"

namespace VideoCommon {

class PendingResults {
public:
    void Add(VAddr addr, u64 size, u32 location, bool skips_write_when_replaced) {
        const u16 mask = size >= TIMESTAMPED_RESULT_SIZE
                             ? 0xFFFFU
                             : static_cast<u16>((1U << size) - 1U);
        results.emplace(addr, Result{location, size, mask, skips_write_when_replaced});
    }

    void Completed(VAddr addr, u32 location) {
        if (const Map::iterator it = Find(addr, location); it != results.end()) {
            results.erase(it);
        }
    }

    void Replaced(VAddr addr, u32 location) {
        // An ordinary report still writes when its fence signals, possibly past a shorter one
        if (const Map::iterator it = Find(addr, location);
            it != results.end() && it->second.skips_write_when_replaced) {
            results.erase(it);
        }
    }

    void Cancel(VAddr addr, u32 location) {
        if (const Map::iterator it = Find(addr, location); it != results.end()) {
            results.erase(it);
        }
    }

    /// Clears bytes overlapping `[write_addr, write_addr + write_size)` from this pending entry,
    /// erasing it once no pending bytes remain.
    void MaskBytes(VAddr addr, u32 location, VAddr write_addr, u64 write_size) {
        const Map::iterator it = Find(addr, location);
        if (it == results.end() || write_size == 0) {
            return;
        }
        const u16 ov_mask = OverlapMask(it->first, it->second.size, write_addr, write_size);
        it->second.remaining_mask = static_cast<u16>(it->second.remaining_mask & ~ov_mask);
        if (it->second.remaining_mask == 0) {
            results.erase(it);
        }
    }

    [[nodiscard]] bool Any(VAddr addr, u64 size) const {
        if (size == 0) {
            return false;
        }
        const VAddr begin = addr >= TIMESTAMPED_RESULT_SIZE - 1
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
    static constexpr u64 TIMESTAMPED_RESULT_SIZE = 16;

    static u16 OverlapMask(VAddr entry_addr, u64 entry_size, VAddr range_addr, u64 range_size) {
        const u64 entry_end = entry_addr + entry_size;
        const u64 range_end = range_addr + range_size;
        if (entry_addr >= range_end || range_addr >= entry_end) {
            return 0;
        }
        const u64 ov_begin = (range_addr > entry_addr ? range_addr : entry_addr) - entry_addr;
        const u64 ov_end = (range_end < entry_end ? range_end : entry_end) - entry_addr;
        const u32 count = static_cast<u32>(ov_end - ov_begin);
        return static_cast<u16>(
            ((count >= TIMESTAMPED_RESULT_SIZE ? 0xFFFFU : ((1U << count) - 1U)) << ov_begin) &
            0xFFFFU);
    }

    struct Result {
        u32 location;
        u64 size;
        u16 remaining_mask;
        bool skips_write_when_replaced;
    };
    using Map = std::multimap<VAddr, Result>;

    Map::iterator Find(VAddr addr, u32 location) {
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
