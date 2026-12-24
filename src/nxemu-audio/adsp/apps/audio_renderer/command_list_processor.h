// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <string>

#include <nxemu-module-spec/audio.h>
#include <nxemu-module-spec/cpu.h>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/command/command_list_header.h"

class AudioSinkStream;

class CommandListProcessor
{
public:
    void Initialize(IAudioHost & host, IMemory & memory, uint8_t * workbuffer, uint64_t workbuffer_size, uint64_t offset, uint64_t size, AudioSinkStream * stream);

    uint32_t GetRemainingCommandCount() const;

    AudioSinkStream * GetOutputSinkStream() const;

    void Process(uint32_t session_id);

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
    uint8_t * workbuffer{};
    uint64_t workbuffer_size{};
    AudioSinkStream * stream{};
    CommandListHeader * header{};
    uint8_t * commands{};
    uint64_t commands_buffer_size{};
    uint32_t command_count{};
    uint32_t sample_count{};
    uint32_t target_sample_rate{};
    std::span<int32_t> mix_buffers{};
    uint32_t buffer_count{};
    uint32_t processed_command_count{};
    // In microseconds
    uint64_t start_time{};
    uint64_t current_processing_time{};
    uint64_t end_time{};
    std::string last_dump{}; // Only a changed list is dumped
};
