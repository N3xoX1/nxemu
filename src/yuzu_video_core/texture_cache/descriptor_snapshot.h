// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <span>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon {

template <typename Descriptor, typename Memory>
bool RefreshDescriptorSnapshot(const Memory& memory, GPUVAddr address, size_t count,
                               std::vector<Descriptor>& snapshot,
                               std::vector<Descriptor>& scratch) {
    if (count == 0) {
        const bool changed = !snapshot.empty();
        snapshot.clear();
        return changed;
    }
    const size_t bytes = count * sizeof(Descriptor);
    const uint8_t* guest = memory.GetSpan(address, bytes);
    if (!guest) {
        if (snapshot.size() == count &&
            memory.MatchesBlockUnsafe(address,
                                      {reinterpret_cast<const uint8_t*>(snapshot.data()), bytes})) {
            return false;
        }
        scratch.resize(count);
        memory.ReadBlockUnsafe(address, scratch.data(), bytes);
        guest = reinterpret_cast<const uint8_t*>(scratch.data());
    }
    if (snapshot.size() == count && std::memcmp(snapshot.data(), guest, bytes) == 0) {
        return false;
    }
    snapshot.resize(count);
    std::memcpy(snapshot.data(), guest, bytes);
    return true;
}

} // namespace VideoCommon
