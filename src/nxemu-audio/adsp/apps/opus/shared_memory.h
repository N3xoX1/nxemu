// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

struct OpusSharedMemory
{
    std::array<uint8_t, 0x100> channel_mapping{};
    std::array<uint64_t, 16> host_send_data{};
    std::array<uint64_t, 16> dsp_return_data{};
};
