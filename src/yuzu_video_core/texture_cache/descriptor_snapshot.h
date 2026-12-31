// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <span>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon {

/// Copies `count` descriptors at `address` into `snapshot`, returning whether they differ. With
/// `changed`, it also receives the indices that differ when the count is the same as before.
template <typename Descriptor, typename Memory>
bool RefreshDescriptorSnapshot(const Memory& memory, GPUVAddr address, size_t count,
                               std::vector<Descriptor>& snapshot,
                               std::vector<Descriptor>& scratch,
                               std::vector<uint32_t>* changed = nullptr) {
    if (changed) {
        changed->clear();
    }
    if (count == 0) {
        const bool was_empty = snapshot.empty();
        snapshot.clear();
        return !was_empty;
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
    if (changed && snapshot.size() == count) {
        for (size_t index = 0; index < count; ++index) {
            if (std::memcmp(&snapshot[index], guest + index * sizeof(Descriptor),
                            sizeof(Descriptor)) != 0) {
                changed->push_back(static_cast<uint32_t>(index));
            }
        }
    }
    snapshot.resize(count);
    std::memcpy(snapshot.data(), guest, bytes);
    return true;
}

} // namespace VideoCommon
