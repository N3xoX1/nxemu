// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/asserts.h"
#include <cstdint>
#include "core/hardware_properties.h"

namespace Kernel {

class KAffinityMask {
public:
    constexpr KAffinityMask() = default;

    constexpr uint64_t GetAffinityMask() const {
        return m_mask;
    }

    void SetAffinityMask(uint64_t new_mask) {
        ASSERT((new_mask & ~AllowedAffinityMask()) == 0);
        m_mask = new_mask;
    }

    bool GetAffinity(int32_t core) const {
        return (m_mask & GetCoreBit(core)) != 0;
    }

    void SetAffinity(int32_t core, bool set) {
        if (set) {
            m_mask |= GetCoreBit(core);
        } else {
            m_mask &= ~GetCoreBit(core);
        }
    }

    void SetAll() {
        m_mask = AllowedAffinityMask();
    }

private:
    static uint64_t GetCoreBit(int32_t core) {
        ASSERT(0 <= core && core < static_cast<int32_t>(Hardware::MaxCoreCount));
        return (1ULL << core);
    }

    static uint64_t AllowedAffinityMask() {
        return (1ULL << Hardware::EmulatedCoreCount()) - 1;
    }

    uint64_t m_mask{};
};

} // namespace Kernel
