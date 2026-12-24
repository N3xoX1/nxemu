// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include "yuzu_common/common_types.h"

namespace Common::Arm64
{
class NativeClock
{
public:
    using FactorType = std::array<u64, 2>;

    // Only the counter handlers use the factor, and the test runs none of them.
    FactorType GetGuestCNTFRQFactor() const
    {
        return {};
    }
};
} // namespace Common::Arm64
