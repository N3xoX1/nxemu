// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <optional>

#include "yuzu_common/common_types.h"

namespace Tegra {

// Switch 2 games drive Ampere classes, Turing macros, SM86 shaders and swap two bits of the GOB swizzle.
inline std::atomic<bool> switch2_gpu{false};

[[nodiscard]] inline bool IsSwitch2Gpu() {
    return switch2_gpu.load(std::memory_order_relaxed);
}

[[nodiscard]] constexpr bool IsSwitch2ProgramId(uint64_t program_id) {
    constexpr uint64_t SWITCH2_PROGRAM_ID_PREFIX = 0x04;
    return (program_id >> 56) == SWITCH2_PROGRAM_ID_PREFIX;
}

// GPU address of a page that holds the value of every syncpoint. Channels acquire on it to wait for other queues.
inline std::atomic<uint64_t> syncpoint_page{0};

inline constexpr uint32_t SYNCPOINT_PAGE_ENTRIES = 192;

[[nodiscard]] inline std::optional<uint32_t> SyncpointAt(uint64_t gpu_address) {
    const uint64_t page = syncpoint_page.load(std::memory_order_relaxed);
    if (page == 0 || gpu_address < page || gpu_address >= page + SYNCPOINT_PAGE_ENTRIES * sizeof(uint32_t)) {
        return std::nullopt;
    }
    return static_cast<uint32_t>((gpu_address - page) / sizeof(uint32_t));
}

} // namespace Tegra
