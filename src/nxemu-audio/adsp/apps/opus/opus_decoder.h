// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <thread>

#include <nxemu-module-spec/audio.h>

#include "nxemu-audio/adsp/apps/opus/shared_memory.h"
#include "nxemu-audio/adsp/mailbox.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::OpusDecoder
{

enum Message : u32
{
    Invalid = 0,
    Start = 1,
    Shutdown = 2,
    StartOK = 11,
    ShutdownOK = 12,
    GetWorkBufferSize = 21,
    InitializeDecodeObject = 22,
    ShutdownDecodeObject = 23,
    DecodeInterleaved = 24,
    MapMemory = 25,
    UnmapMemory = 26,
    GetWorkBufferSizeForMultiStream = 27,
    InitializeMultiStreamDecodeObject = 28,
    ShutdownMultiStreamDecodeObject = 29,
    DecodeInterleavedForMultiStream = 30,

    GetWorkBufferSizeOK = 41,
    InitializeDecodeObjectOK = 42,
    ShutdownDecodeObjectOK = 43,
    DecodeInterleavedOK = 44,
    MapMemoryOK = 45,
    UnmapMemoryOK = 46,
    GetWorkBufferSizeForMultiStreamOK = 47,
    InitializeMultiStreamDecodeObjectOK = 48,
    ShutdownMultiStreamDecodeObjectOK = 49,
    DecodeInterleavedForMultiStreamOK = 50,
};

class OpusDecoder
{
public:
    explicit OpusDecoder(IAudioHost & host);
    ~OpusDecoder();

    bool IsRunning() const noexcept
    {
        return running;
    }

    void Send(Direction dir, u32 message);
    u32 Receive(Direction dir, std::stop_token stop_token = {});

    void SetSharedMemory(SharedMemory & shared_memory_)
    {
        shared_memory = &shared_memory_;
    }

private:
    void Init(std::stop_token stop_token);
    void Main(std::stop_token stop_token);

    IAudioHost & host;
    Mailbox mailbox;
    std::jthread init_thread{};
    std::jthread main_thread{};
    bool running{};
    // Input is set by the host before each mailbox message; the results are written back here.
    SharedMemory * shared_memory{};
};

} // namespace AudioCore::ADSP::OpusDecoder
