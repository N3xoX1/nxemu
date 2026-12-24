// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

#include "common/bounded_threadsafe_queue.h"

enum class AppMailboxId : uint32_t
{
    Invalid = 0,
    AudioRenderer = 50,
    AudioRendererMemoryMapUnmap = 51,
};

enum class MailboxDirection : uint32_t
{
    Host,
    DSP,
};

class AdspMailbox
{
public:
    void Initialize(AppMailboxId id_)
    {
        Reset();
        id = id_;
    }

    AppMailboxId Id() const noexcept
    {
        return id;
    }

    void Send(MailboxDirection dir, uint32_t message)
    {
        Common::SPSCQueue<uint32_t> & queue = dir == MailboxDirection::Host ? host_queue : adsp_queue;
        queue.EmplaceWait(message);
    }

    uint32_t Receive(MailboxDirection dir, std::stop_token stop_token = {})
    {
        Common::SPSCQueue<uint32_t> & queue = dir == MailboxDirection::Host ? host_queue : adsp_queue;
        return queue.PopWait(stop_token);
    }

    void Reset()
    {
        id = AppMailboxId::Invalid;
        uint32_t t{};
        while (host_queue.TryPop(t))
        {
        }
        while (adsp_queue.TryPop(t))
        {
        }
    }

private:
    AppMailboxId id{0};
    Common::SPSCQueue<uint32_t> host_queue;
    Common::SPSCQueue<uint32_t> adsp_queue;
};
