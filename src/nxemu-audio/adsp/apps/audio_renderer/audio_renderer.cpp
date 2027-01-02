// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstdint>

#include "common/thread.h"
#if defined(__x86_64__) || defined(_M_X64)
#include "common/x64/cpu_detect.h"
#endif
#include "module_common/log.h"
#include "nxemu-audio/adsp/apps/audio_renderer/audio_renderer.h"
#include "nxemu-audio/common/common.h"
#include "nxemu-audio/sink/sink.h"

AdspAudioRenderer::AdspAudioRenderer(IAudioHost & host_, AudioSink & sink_) :
    host{host_},
    sink{sink_}
{
#if defined(__x86_64__) || defined(_M_X64)
    // The first call can take 30 ms, more than the audio thread has for a frame.
    Common::GetCPUCaps();
#endif
}

AdspAudioRenderer::~AdspAudioRenderer()
{
    Stop();
}

void AdspAudioRenderer::Start()
{
    CreateSinkStreams();

    mailbox.Initialize(AppMailboxId::AudioRenderer);

    main_thread = std::jthread([this](std::stop_token stop_token) { Main(stop_token); });

    mailbox.Send(MailboxDirection::DSP, Message::InitializeOK);
    if (mailbox.Receive(MailboxDirection::Host) != Message::InitializeOK)
    {
        LOG_ERROR(Service_Audio, "Host Audio Renderer -- Failed to receive shutdown message response from ADSP!");
        return;
    }
    running = true;
}

void AdspAudioRenderer::Stop()
{
    if (!running)
    {
        return;
    }

    mailbox.Send(MailboxDirection::DSP, Message::Shutdown);
    if (mailbox.Receive(MailboxDirection::Host) != Message::Shutdown)
    {
        LOG_ERROR(Service_Audio, "Host Audio Renderer -- Failed to receive shutdown message response from ADSP!");
    }
    main_thread.request_stop();
    main_thread.join();

    for (AudioSinkStream *& stream : streams)
    {
        if (stream)
        {
            stream->Stop();
            sink.CloseStream(stream);
            stream = nullptr;
        }
    }
    running = false;
}

void AdspAudioRenderer::Signal()
{
    signalled_tick = host.GlobalTimeNs();
    Send(MailboxDirection::DSP, Message::Render);
}

void AdspAudioRenderer::Wait()
{
    uint32_t msg = Receive(MailboxDirection::Host);
    if (msg != Message::RenderResponse)
    {
        LOG_ERROR(Service_Audio, "Did not receive the expected render response from the AudioRenderer! Expected {}, got {}", Message::RenderResponse, msg);
    }
    PostDSPClearCommandBuffer();
}

void AdspAudioRenderer::Send(MailboxDirection dir, uint32_t message)
{
    mailbox.Send(dir, std::move(message));
}

uint32_t AdspAudioRenderer::Receive(MailboxDirection dir)
{
    return mailbox.Receive(dir);
}

void AdspAudioRenderer::SetCommandBuffer(int32_t session_id, IMemory & memory, uint8_t * workbuffer, uint64_t workbuffer_size, uint64_t offset, uint64_t size, bool reset) noexcept
{
    AdspCommandBuffer & command_buffer{command_buffers[session_id]};
    command_buffer.memory = &memory;
    command_buffer.workbuffer = workbuffer;
    command_buffer.workbuffer_size = workbuffer_size;
    command_buffer.offset = offset;
    command_buffer.size = size;
    command_buffer.reset_buffer = reset;
}

void AdspAudioRenderer::PostDSPClearCommandBuffer() noexcept
{
    for (AdspCommandBuffer & buffer : command_buffers)
    {
        buffer.workbuffer = nullptr;
        buffer.size = 0;
        buffer.reset_buffer = false;
    }
}

uint32_t AdspAudioRenderer::RemainingCommandCount(int32_t session_id) const noexcept
{
    return command_buffers[session_id].remaining_command_count;
}

void AdspAudioRenderer::ClearRemainingCommandCount(int32_t session_id) noexcept
{
    command_buffers[session_id].remaining_command_count = 0;
}

uint64_t AdspAudioRenderer::RenderingStartTick(int32_t session_id) const noexcept
{
    return (1000 * command_buffers[session_id].render_time_taken_us) + signalled_tick;
}

void AdspAudioRenderer::CreateSinkStreams()
{
    uint32_t channels{sink.GetDeviceChannels()};
    for (uint32_t i = 0; i < MaxRendererSessions; i++)
    {
        std::string name{fmt::format("ADSP_RenderStream-{}", i)};
        streams[i] = sink.AcquireSinkStream(host, channels, name, AudioStreamType::Render);
        streams[i]->SetRingSize(4);
    }
}

void AdspAudioRenderer::Main(std::stop_token stop_token)
{
    static constexpr char name[]{"DSP_AudioRenderer_Main"};
    Common::SetCurrentThreadName(name);
    Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);

    if (mailbox.Receive(MailboxDirection::DSP) != Message::InitializeOK)
    {
        LOG_ERROR(Service_Audio, "ADSP Audio Renderer -- Failed to receive initialize message from host!");
        return;
    }

    mailbox.Send(MailboxDirection::Host, Message::InitializeOK);

    while (!stop_token.stop_requested())
    {
        uint32_t msg{mailbox.Receive(MailboxDirection::DSP)};
        switch (msg)
        {
        case Message::Shutdown:
            mailbox.Send(MailboxDirection::Host, Message::Shutdown);
            return;

        case Message::Render:
        {
            if (host.IsShuttingDown()) [[unlikely]]
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                mailbox.Send(MailboxDirection::Host, Message::RenderResponse);
                continue;
            }
            std::array<bool, MaxRendererSessions> buffers_reset{};
            // The game can close or pause session 0 and keep the other one
            bool paced{false};
            const uint64_t start_time{host.GlobalTimeUs()};

            for (uint32_t index = 0; index < MaxRendererSessions; index++)
            {
                AdspCommandBuffer & command_buffer{command_buffers[index]};
                CommandListProcessor & command_list_processor{command_list_processors[index]};

                // Unused sessions have no work buffer.
                if (command_buffer.workbuffer != nullptr)
                {
                    // Commands left over continue the previous list; none left starts a new one.
                    if (command_buffer.remaining_command_count == 0)
                    {
                        command_list_processor.Initialize(host, *command_buffer.memory, command_buffer.workbuffer, command_buffer.workbuffer_size, command_buffer.offset, command_buffer.size, streams[index]);
                    }

                    if (command_buffer.reset_buffer && !buffers_reset[index])
                    {
                        streams[index]->ClearQueue();
                        buffers_reset[index] = true;
                    }

                    if (!paced && !streams[index]->IsPaused())
                    {
                        paced = true;
                        streams[index]->WaitFreeSpace(stop_token);
                    }

                    command_list_processor.Process(index);

                    const uint64_t end_time{host.GlobalTimeUs()};

                    command_buffer.remaining_command_count = command_list_processor.GetRemainingCommandCount();
                    command_buffer.render_time_taken_us = end_time - start_time;
                }
            }

            mailbox.Send(MailboxDirection::Host, Message::RenderResponse);
        }
        break;

        default:
            LOG_WARNING(Service_Audio, "ADSP AudioRenderer received an invalid message, msg={:02X}!", msg);
            break;
        }
    }
}
