// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <vector>

#include "yuzu_video_core/address_types.h"

namespace MTL {
class Buffer;
}

namespace Metal {

/// Bytes of a report the GPU may read from a host buffer
struct HostResult {
    DAddr address{};
    uint32_t size{}; ///< Up to 8
    uint32_t source_offset{};
    MTL::Buffer* source{}; ///< Where the GPU finds them, none when the CPU knows `value`
    uint64_t value{};
    bool is_sum{};
};

/// The copies of one batch run in no order. Where several results share bytes, keeps those of the
/// last one in the list, and leaves the others with what remains of theirs.
inline void KeepNewestBytes(std::vector<HostResult>& results) {
    constexpr uint32_t MaxSize = 8;
    if (results.size() < 2) {
        return;
    }
    std::vector<uint32_t> by_address(results.size());
    for (uint32_t index = 0; index < by_address.size(); ++index) {
        by_address[index] = index;
    }
    std::ranges::sort(by_address, {}, [&](uint32_t index) { return results[index].address; });
    const auto end_of = [&](uint32_t index) { return results[index].address + results[index].size; };
    bool overlaps = false;
    for (size_t i = 1; i < by_address.size() && !overlaps; ++i) {
        overlaps = results[by_address[i]].address < end_of(by_address[i - 1]);
    }
    if (!overlaps) {
        return;
    }
    std::vector<HostResult> kept;
    kept.reserve(results.size());
    for (size_t position = 0; position < by_address.size(); ++position) {
        const uint32_t index = by_address[position];
        const HostResult& result = results[index];
        uint32_t bytes = (1u << result.size) - 1u;
        const auto leave_to = [&](uint32_t other) {
            if (other <= index) {
                return;
            }
            for (uint32_t byte = 0; byte < result.size; ++byte) {
                const DAddr address = result.address + byte;
                if (address >= results[other].address && address < end_of(other)) {
                    bytes &= ~(1u << byte);
                }
            }
        };
        for (size_t i = position; i-- > 0 && results[by_address[i]].address + MaxSize > result.address;) {
            leave_to(by_address[i]);
        }
        for (size_t i = position + 1;
             i < by_address.size() && results[by_address[i]].address < end_of(index); ++i) {
            leave_to(by_address[i]);
        }
        while (bytes != 0) {
            const uint32_t first = static_cast<uint32_t>(std::countr_zero(bytes));
            const uint32_t count = static_cast<uint32_t>(std::countr_one(bytes >> first));
            HostResult part = result;
            part.address += first;
            part.size = count;
            part.source_offset += first;
            part.value >>= first * 8;
            kept.push_back(part);
            bytes &= ~(((1u << count) - 1u) << first);
        }
    }
    results = std::move(kept);
}

} // namespace Metal
