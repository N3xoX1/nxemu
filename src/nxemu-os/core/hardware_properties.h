// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

#include "common/bit_util.h"

namespace Hardware {

constexpr uint32_t MaxCoreCount = 4;

// The Cortex-A57 has 4 watchpoints.
constexpr uint32_t NumWatchpoints = 4;

inline std::atomic<uint32_t> emulated_core_count{MaxCoreCount};

inline uint32_t EmulatedCoreCount() {
    return emulated_core_count.load(std::memory_order_relaxed);
}

inline void SetEmulatedCoreCount(uint32_t count) {
    emulated_core_count.store(count, std::memory_order_relaxed);
}

static constexpr inline size_t NumVirtualCores = Common::BitSize<uint64_t>();

// Programs name virtual cores 0 to 5, and 63 for the last core. The ones past the emulated cores
// share the first ones.
constexpr size_t NumProgramCores = 6;

inline int32_t VirtualToPhysicalCore(size_t virtual_core) {
    const uint32_t count = EmulatedCoreCount();
    if (virtual_core < count) {
        return static_cast<int32_t>(virtual_core);
    }
    if (virtual_core == NumVirtualCores - 1) {
        return static_cast<int32_t>(count - 1);
    }
    if (virtual_core < NumProgramCores) {
        return static_cast<int32_t>(virtual_core % count);
    }
    return 0;
}

static constexpr inline uint64_t VirtualCoreMask = [] {
    uint64_t mask = 0;
    for (size_t i = 0; i < NumVirtualCores; ++i) {
        mask |= (UINT64_C(1) << i);
    }
    return mask;
}();

inline uint64_t ConvertVirtualCoreMaskToPhysical(uint64_t v_core_mask) {
    uint64_t p_core_mask = 0;
    while (v_core_mask != 0) {
        const uint64_t next = std::countr_zero(v_core_mask);
        v_core_mask &= ~(static_cast<uint64_t>(1) << next);
        p_core_mask |= (static_cast<uint64_t>(1) << VirtualToPhysicalCore(next));
    }
    return p_core_mask;
}

} // namespace Hardware
