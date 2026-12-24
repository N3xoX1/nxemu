// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include "nxemu-audio/common/common.h"

struct WaveBufferVersion1
{
    CpuAddr buffer;
    uint64_t buffer_size;
    uint32_t start_offset;
    uint32_t end_offset;
    bool loop;
    bool stream_ended;
    CpuAddr context;
    uint64_t context_size;
};

struct WaveBufferVersion2
{
    CpuAddr buffer;
    CpuAddr context;
    uint64_t buffer_size;
    uint64_t context_size;
    uint32_t start_offset;
    uint32_t end_offset;
    uint32_t loop_start_offset;
    uint32_t loop_end_offset;
    int32_t loop_count;
    bool loop;
    bool stream_ended;
};
