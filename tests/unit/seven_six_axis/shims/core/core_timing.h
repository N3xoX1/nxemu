// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <chrono>

namespace Core::Timing {
class CoreTiming {
public:
    std::chrono::nanoseconds GetGlobalTimeNs() const {
        return std::chrono::nanoseconds{1};
    }
};
} // namespace Core::Timing
