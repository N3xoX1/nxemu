// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Tegra::Engines {

// Keep single-bit access for individual methods. Incrementing packets can
// locate the first side effect by scanning whole words instead.
class ExecutionMask {
public:
    static constexpr size_t size() noexcept { return std::numeric_limits<std::uint16_t>::max(); }
    void reset() noexcept { words.fill({}); }

    std::bitset<64>::reference operator[](size_t i) noexcept { return words[i / 64][i % 64]; }
    bool operator[](size_t i) const noexcept { return words[i / 64][i % 64]; }

    [[nodiscard]] size_t PlainCount(size_t first, size_t count) const noexcept {
        const size_t end = first + count;
        size_t pos = first;
        while (pos < end) {
            const unsigned long long bits = words[pos / 64].to_ullong() >> (pos % 64);
            if (bits) {
                return std::min(count, pos - first + std::countr_zero(bits));
            }
            pos = (pos | 63) + 1;
        }
        return count;
    }

private:
    std::array<std::bitset<64>, 1024> words{};
};

} // namespace Tegra::Engines
