// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <thread>

#include <nxemu-module-spec/audio.h>

#include "nxemu-audio/adsp/apps/opus/shared_memory.h"
#include "nxemu-audio/adsp/mailbox.h"
#include "yuzu_common/common_types.h"

class AdspOpusDecoder
{
public:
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

    explicit AdspOpusDecoder(IAudioHost & host);
    ~AdspOpusDecoder();

    bool IsRunning() const noexcept
    {
        return running;
    }

    void Send(MailboxDirection dir, u32 message);
    u32 Receive(MailboxDirection dir, std::stop_token stop_token = {});

    void SetSharedMemory(OpusSharedMemory & shared_memory_)
    {
        shared_memory = &shared_memory_;
    }

private:
    void Init(std::stop_token stop_token);
    void Main(std::stop_token stop_token);

    IAudioHost & host;
    AdspMailbox mailbox;
    std::jthread init_thread{};
    std::jthread main_thread{};
    bool running{};
    // Input is set by the host before each mailbox message; the results are written back here.
    OpusSharedMemory * shared_memory{};
};
