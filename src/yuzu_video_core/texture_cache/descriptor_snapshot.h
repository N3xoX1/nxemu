// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <span>
#include <vector>

#include "yuzu_common/common_types.h"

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
    const u8* guest = memory.GetSpan(address, bytes);
    if (!guest) {
        if (snapshot.size() == count &&
            memory.MatchesBlockUnsafe(address,
                                      {reinterpret_cast<const u8*>(snapshot.data()), bytes})) {
            return false;
        }
        scratch.resize(count);
        memory.ReadBlockUnsafe(address, scratch.data(), bytes);
        guest = reinterpret_cast<const u8*>(scratch.data());
    }
    if (snapshot.size() == count && std::memcmp(snapshot.data(), guest, bytes) == 0) {
        return false;
    }
    snapshot.resize(count);
    std::memcpy(snapshot.data(), guest, bytes);
    return true;
}

} // namespace VideoCommon
