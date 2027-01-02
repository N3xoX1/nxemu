// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace Common
{

/// RAM of the host, in bytes. All zero when the system does not tell.
struct SystemMemory
{
    uint64_t total{};
    uint64_t available{}; ///< What can still be taken without swapping

    /// What must stay available for the system and the other programs
    [[nodiscard]] constexpr uint64_t Reserve() const noexcept
    {
        return std::clamp<uint64_t>(total / 8, uint64_t{512} << 20, uint64_t{1536} << 20);
    }

    /// How much of the reserve is gone
    [[nodiscard]] constexpr uint64_t Shortage() const noexcept
    {
        return total != 0 && available < Reserve() ? Reserve() - available : 0;
    }

    /// Less than half of the reserve is left: only what is needed right now should take more
    [[nodiscard]] constexpr bool IsCritical() const noexcept
    {
        return Shortage() > Reserve() / 2;
    }
};

[[nodiscard]] SystemMemory QuerySystemMemory() noexcept;

/// The same from a sample at most half a second old, for code that asks at each frame. It shows
/// no shortage on Apple systems while the kernel sees none: they fill the RAM on purpose.
[[nodiscard]] SystemMemory RecentSystemMemory() noexcept;

/// Reads the text of /proc/meminfo
[[nodiscard]] SystemMemory ParseMemInfo(std::string_view text) noexcept;

} // namespace Common
