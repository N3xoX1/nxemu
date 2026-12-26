// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_field.h"
#include <array>
#include <cstdint>

namespace Service::PSC {

using OverlayNotification = std::array<uint64_t, 0x10>;
static_assert(sizeof(OverlayNotification) == 0x80, "OverlayNotification has incorrect size");

union MessageFlags {
    uint64_t raw;
    BitField<0, 8, uint64_t> message_type;
    BitField<8, 8, uint64_t> queue_type;
};
static_assert(sizeof(MessageFlags) == 0x8, "MessageFlags has incorrect size");

} // namespace Service::PSC
