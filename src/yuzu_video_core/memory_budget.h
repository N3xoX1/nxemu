// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>

#include "common/literals.h"
#include <cstdint>

namespace VideoCommon {

using namespace Common::Literals;

/// Levels of video memory use at which the caches free more and more. The buffer cache, the
/// texture cache and the pipelines built ahead of time all read them from here, so that they
/// agree on what "nearly full" means.
struct MemoryBudget {
    /// The least a cache keeps for itself, whatever the size of the device
    struct Floor {
        int64_t expected;
        int64_t critical;
    };

    /// Part of the budget the levels are taken from
    static constexpr int64_t Target = 4_GiB;

    uint64_t minimum;   ///< Below this nothing is evicted
    uint64_t expected;  ///< From here, what was not used lately goes, written back if needed
    uint64_t critical;  ///< From here, even what is costly to load goes
    uint64_t emergency; ///< From here, nothing is kept for being costly to load

    [[nodiscard]] static constexpr MemoryBudget From(uint64_t device_memory, Floor floor) noexcept {
        const int64_t budget = static_cast<int64_t>(device_memory);
        const int64_t target = std::min(budget, Target);
        const int64_t expected = std::min(budget - 6 * target / 10, budget - int64_t{1_GiB});
        const int64_t critical = std::min(budget - Vacancy(budget), budget - int64_t{512_MiB});
        MemoryBudget levels{};
        levels.minimum = static_cast<uint64_t>((budget - target) / 2);
        levels.expected = static_cast<uint64_t>(std::max(expected, floor.expected));
        levels.critical = static_cast<uint64_t>(std::max(critical, floor.critical));
        levels.emergency = std::max(levels.critical, static_cast<uint64_t>(std::max<int64_t>(budget - int64_t{256_MiB}, 0)));
        return levels;
    }

    /// Work done ahead of time stops here, a little before the caches evict what is in use
    [[nodiscard]] static constexpr bool HoldsBackSpeculation(uint64_t usage, uint64_t device_memory) noexcept {
        if (device_memory == 0) {
            return false; // Unknown
        }
        const int64_t budget = static_cast<int64_t>(device_memory);
        const int64_t margin = std::min<int64_t>(budget / 16, 256_MiB);
        return static_cast<int64_t>(usage) >= budget - Vacancy(budget) - margin;
    }

private:
    [[nodiscard]] static constexpr int64_t Vacancy(int64_t budget) noexcept {
        return 2 * std::min(budget, Target) / 10;
    }
};

} // namespace VideoCommon
