// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "nxemu-audio/common/common.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::Renderer {

struct CommandListHeader {
    u64 buffer_size;
    u32 command_count;
    WorkbufferOffset samples_buffer; // s32 samples
    u64 samples_buffer_count;
    s16 buffer_count;
    u32 sample_count;
    u32 sample_rate;
};

} // namespace AudioCore::Renderer
