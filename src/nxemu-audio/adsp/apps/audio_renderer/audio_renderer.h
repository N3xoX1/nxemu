// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <thread>

#include <nxemu-module-spec/audio.h>
#include <nxemu-module-spec/cpu.h>

#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_buffer.h"
#include "nxemu-audio/adsp/apps/audio_renderer/command_list_processor.h"
#include "nxemu-audio/adsp/mailbox.h"
#include "nxemu-audio/sink/reader_writer_queue.h"

class AudioSink;

class AdspAudioRenderer : public IAudioRenderer
{
public:
    enum Message : uint32_t
    {
        Invalid = 0,
        MapUnmap_Map = 1,
        MapUnmap_MapResponse = 2,
        MapUnmap_Unmap = 3,
        MapUnmap_UnmapResponse = 4,
        MapUnmap_InvalidateCache = 5,
        MapUnmap_InvalidateCacheResponse = 6,
        MapUnmap_Shutdown = 7,
        MapUnmap_ShutdownResponse = 8,
        InitializeOK = 22,
        RenderResponse = 32,
        Render = 42,
        Shutdown = 52,
    };

    explicit AdspAudioRenderer(IAudioHost & host, AudioSink & sink);
    ~AdspAudioRenderer();

    void Start() override;

    void Stop() override;

    void Signal() override;
    void Wait() override;

    void Send(MailboxDirection dir, uint32_t message);
    uint32_t Receive(MailboxDirection dir);

    void SetCommandBuffer(int32_t session_id, IMemory & memory, uint8_t * workbuffer, uint64_t workbuffer_size, uint64_t offset, uint64_t size, bool reset) noexcept override;
    uint32_t RemainingCommandCount(int32_t session_id) const noexcept override;
    void ClearRemainingCommandCount(int32_t session_id) noexcept override;
    uint64_t RenderingStartTick(int32_t session_id) const noexcept override;

private:
    void Main(std::stop_token stop_token);

    void CreateSinkStreams();

    void PostDSPClearCommandBuffer() noexcept;

    IAudioHost & host;
    AudioSink & sink;
    AdspMailbox mailbox;
    std::jthread main_thread{};
    std::atomic<bool> running{};
    std::array<AdspCommandBuffer, MaxRendererSessions> command_buffers{};
    std::array<CommandListProcessor, MaxRendererSessions> command_list_processors{};
    std::array<AudioSinkStream *, MaxRendererSessions> streams{};
    uint64_t signalled_tick{0}; // In ns
};
