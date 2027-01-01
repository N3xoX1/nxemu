// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon {

/// Appends the indices of the descriptors that differ between two arrays of the same size
template <typename Descriptor>
void FindChangedDescriptors(std::span<const Descriptor> snapshot, const uint8_t* guest,
                            std::vector<uint32_t>& changed) {
    // Most blocks are equal: compare them whole before looking for the descriptor
    constexpr size_t BLOCK = 64;
    for (size_t first = 0; first < snapshot.size(); first += BLOCK) {
        const size_t last = std::min(first + BLOCK, snapshot.size());
        if (std::memcmp(&snapshot[first], guest + first * sizeof(Descriptor),
                        (last - first) * sizeof(Descriptor)) == 0) {
            continue;
        }
        for (size_t index = first; index < last; ++index) {
            if (std::memcmp(&snapshot[index], guest + index * sizeof(Descriptor),
                            sizeof(Descriptor)) != 0) {
                changed.push_back(static_cast<uint32_t>(index));
            }
        }
    }
}

/// Copies the guest descriptors to the snapshot and returns true when any of them changed.
/// `changed` receives the indices that changed, and nothing when the number of entries did.
template <typename Descriptor, typename Memory>
bool RefreshDescriptorSnapshot(const Memory& memory, GPUVAddr address, size_t count,
                               std::vector<Descriptor>& snapshot,
                               std::vector<Descriptor>& scratch,
                               std::vector<uint32_t>* changed = nullptr) {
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
    if (changed && snapshot.size() == count) {
        FindChangedDescriptors(std::span<const Descriptor>(snapshot), guest, *changed);
    }
    snapshot.resize(count);
    std::memcpy(snapshot.data(), guest, bytes);
    return true;
}

} // namespace VideoCommon
