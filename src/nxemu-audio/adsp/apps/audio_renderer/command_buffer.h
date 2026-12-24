// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include <nxemu-module-spec/cpu.h>

#include "nxemu-audio/common/common.h"

struct AdspCommandBuffer
{
    // Set by the host
    IMemory * memory{};
    uint8_t * workbuffer{};
    uint64_t workbuffer_size{};
    uint64_t offset{};
    uint64_t size{};
    bool reset_buffer{};
    // Set by the DSP
    uint32_t remaining_command_count{};
    uint64_t render_time_taken_us{};
};
