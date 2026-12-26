// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <tuple>

#include "common/bit_util.h"
#include <cstdint>

namespace Hardware {

// Virtual to Physical core map.
constexpr std::array<int32_t, Common::BitSize<uint64_t>()> VirtualToPhysicalCoreMap{
    0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3,
};

static constexpr inline size_t NumVirtualCores = Common::BitSize<uint64_t>();

static constexpr inline uint64_t VirtualCoreMask = [] {
    uint64_t mask = 0;
    for (size_t i = 0; i < NumVirtualCores; ++i) {
        mask |= (UINT64_C(1) << i);
    }
    return mask;
}();

static constexpr inline uint64_t ConvertVirtualCoreMaskToPhysical(uint64_t v_core_mask) {
    uint64_t p_core_mask = 0;
    while (v_core_mask != 0) {
        const uint64_t next = std::countr_zero(v_core_mask);
        v_core_mask &= ~(static_cast<uint64_t>(1) << next);
        p_core_mask |= (static_cast<uint64_t>(1) << VirtualToPhysicalCoreMap[next]);
    }
    return p_core_mask;
}

} // namespace Hardware
