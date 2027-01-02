// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include "yuzu_common/typed_address.h"

namespace Core::Memory {
struct Memory {
    int writes{};
    uint64_t last_address{};
    bool WriteBlock(Common::ProcessAddress address, const void*, std::size_t) {
        ++writes;
        last_address = address.GetValue();
        return true;
    }
};
} // namespace Core::Memory
