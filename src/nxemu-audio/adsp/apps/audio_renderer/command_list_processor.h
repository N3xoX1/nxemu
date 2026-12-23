// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>

#include <nxemu-module-spec/audio.h>
#include <nxemu-module-spec/cpu.h>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/command/command_list_header.h"
#include "yuzu_common/common_types.h"

class AudioSinkStream;

class CommandListProcessor
{
public:
    void Initialize(IAudioHost & host, IMemory & memory, u8 * workbuffer, u64 workbuffer_size, u64 offset, u64 size, AudioSinkStream * stream);

    u32 GetRemainingCommandCount() const;

    AudioSinkStream * GetOutputSinkStream() const;

    void Process(u32 session_id);

    template <typename T>
    T * WorkbufferAt(WorkbufferOffset offset) const
    {
        if (offset == NoWorkbufferOffset)
        {
            return nullptr;
        }
        return reinterpret_cast<T *>(workbuffer + offset);
    }

    IAudioHost * host{};
    IMemory * memory{};
    u8 * workbuffer{};
    u64 workbuffer_size{};
    AudioSinkStream * stream{};
    CommandListHeader * header{};
    u8 * commands{};
    u64 commands_buffer_size{};
    u32 command_count{};
    u32 sample_count{};
    u32 target_sample_rate{};
    std::span<s32> mix_buffers{};
    u32 buffer_count{};
    u32 processed_command_count{};
    // In microseconds
    u64 start_time{};
    u64 current_processing_time{};
    u64 end_time{};
    std::string last_dump{}; // Only a changed list is dumped
};
