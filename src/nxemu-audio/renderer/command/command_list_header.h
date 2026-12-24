// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include "nxemu-audio/common/common.h"

struct CommandListHeader
{
    uint64_t buffer_size;
    uint32_t command_count;
    WorkbufferOffset samples_buffer; // int32_t samples
    uint64_t samples_buffer_count;
    int16_t buffer_count;
    uint32_t sample_count;
    uint32_t sample_rate;
};
