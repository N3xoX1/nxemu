// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_field.h"
#include <cstdint>

namespace Tegra {

enum class SubmissionMode : uint32_t {
    IncreasingOld = 0,
    Increasing = 1,
    NonIncreasingOld = 2,
    NonIncreasing = 3,
    Inline = 4,
    IncreaseOnce = 5
};

union CommandHeader {
    uint32_t argument;
    BitField<0, 13, uint32_t> method;
    BitField<0, 24, uint32_t> method_count_;
    BitField<13, 3, uint32_t> subchannel;
    BitField<16, 13, uint32_t> arg_count;
    BitField<16, 13, uint32_t> method_count;
    BitField<29, 3, SubmissionMode> mode;
};
static_assert(std::is_standard_layout_v<CommandHeader>, "CommandHeader is not standard layout");
static_assert(sizeof(CommandHeader) == sizeof(uint32_t), "CommandHeader has incorrect size!");

} // namespace Tegra
