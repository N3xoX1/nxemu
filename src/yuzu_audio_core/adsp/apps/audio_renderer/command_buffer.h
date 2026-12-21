// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nxemu-module-spec/cpu.h>

#include "yuzu_audio_core/common/common.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {

struct CommandBuffer {
    // Set by the host
    IMemory* memory{};
    u8* workbuffer{};
    u64 workbuffer_size{};
    u64 offset{};
    u64 size{};
    bool reset_buffer{};
    // Set by the DSP
    u32 remaining_command_count{};
    u64 render_time_taken_us{};
};

} // namespace AudioCore::ADSP::AudioRenderer
