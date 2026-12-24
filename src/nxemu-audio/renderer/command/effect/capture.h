// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"

class CommandListProcessor;

struct CaptureCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    int16_t input;
    int16_t output;
    CpuAddr send_buffer_info;
    CpuAddr send_buffer;
    uint32_t count_max;
    uint32_t write_offset;
    uint32_t update_count;
    bool effect_enabled;
};
