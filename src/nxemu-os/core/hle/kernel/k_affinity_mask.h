// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/asserts.h"
#include <cstdint>
#include "yuzu_common/hardware_properties.h"

namespace Kernel {

class KAffinityMask {
public:
    constexpr KAffinityMask() = default;

    constexpr uint64_t GetAffinityMask() const {
        return m_mask;
    }

    constexpr void SetAffinityMask(uint64_t new_mask) {
        ASSERT((new_mask & ~AllowedAffinityMask) == 0);
        m_mask = new_mask;
    }

    constexpr bool GetAffinity(int32_t core) const {
        return (m_mask & GetCoreBit(core)) != 0;
    }

    constexpr void SetAffinity(int32_t core, bool set) {
        if (set) {
            m_mask |= GetCoreBit(core);
        } else {
            m_mask &= ~GetCoreBit(core);
        }
    }

    constexpr void SetAll() {
        m_mask = AllowedAffinityMask;
    }

private:
    static constexpr uint64_t GetCoreBit(int32_t core) {
        ASSERT(0 <= core && core < static_cast<int32_t>(Hardware::NUM_CPU_CORES));
        return (1ULL << core);
    }

    static constexpr uint64_t AllowedAffinityMask = (1ULL << Hardware::NUM_CPU_CORES) - 1;

    uint64_t m_mask{};
};

} // namespace Kernel
