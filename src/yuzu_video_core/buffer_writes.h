// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <type_traits>

// The upload command buffer runs before the main command buffer. A false
// negative here could move a read ahead of its producer.
namespace VideoCommon {

template <typename Handle>
class BufferWrites {
public:
    static constexpr size_t Limit = 512;

    void Mark(Handle buffer) noexcept {
        if (!buffer || saturated) {
            return;
        }
        const size_t slot = FindSlot(buffer);
        if (occupied[slot]) {
            return;
        }
        if (count == Limit) {
            // Bound memory and probe cost. Disable reordering until the next context.
            saturated = true;
            return;
        }
        if (count == 0) {
            first = buffer;
        }
        keys[slot] = buffer;
        occupied.set(slot);
        ++count;
    }

    bool Contains(Handle buffer) const noexcept {
        if (count <= 1) {
            return count && first == buffer;
        }
        return saturated || occupied[FindSlot(buffer)];
    }

    bool Empty() const noexcept { return count == 0; }

    void Clear() noexcept {
        occupied.reset();
        count = 0;
        saturated = false;
    }

private:
    static constexpr size_t Slots = Limit * 2;

    size_t FindSlot(Handle buffer) const noexcept {
        // Mix high and low bits for aligned pointers and validation-layer handles.
        const uint64_t value = [](Handle h) -> uint64_t {
            if constexpr (std::is_pointer_v<Handle>) {
                return reinterpret_cast<uintptr_t>(h);
            } else {
                return h;
            }
        }(buffer);
        size_t slot = (value * 0x9e3779b97f4a7c15ULL) >> (64 - std::countr_zero(Slots));
        while (occupied[slot] && keys[slot] != buffer) {
            slot = (slot + 1) & (Slots - 1);
        }
        return slot;
    }

    std::array<Handle, Slots> keys;
    std::bitset<Slots> occupied;
    Handle first{};
    size_t count{};
    bool saturated{};
};

} // namespace VideoCommon
