// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <memory>

#include "common/asserts.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/control/scheduler.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/gpu_thread.h"

namespace Tegra::Control {
Scheduler::Scheduler(GPU& gpu_) : gpu{gpu_} {}

Scheduler::~Scheduler() = default;

void Scheduler::Push(int32_t channel, CommandList&& entries) {
    std::unique_lock lk(scheduling_guard);
    std::unordered_map<int32_t, std::shared_ptr<ChannelState>>::iterator it = channels.find(channel);
    ASSERT(it != channels.end());
    std::shared_ptr<ChannelState> channel_state = it->second;
    channel_state->dma_pusher->Push(std::move(entries));
    if (channel_state->dma_pusher->HasPendingAcquire()) {
        // Its earlier lists run first
        return;
    }
    Dispatch(*channel_state);
    if (channel_state->dma_pusher->HasPendingAcquire()) {
        pending_channels.push_back(std::move(channel_state));
    }
}

void Scheduler::Dispatch(ChannelState& channel_state) {
    gpu.BackQueue().Push([this, bind_id = channel_state.bind_id] { gpu.BindChannel(bind_id); },
                         VideoCommon::GPUThread::BackQueue::Writes::Nothing);
    channel_state.dma_pusher->DispatchCalls();
}

void Scheduler::ResumePendingChannels() {
    std::unique_lock lk(scheduling_guard);
    // Running one channel can release the semaphore another one waits on
    for (bool progress = true; progress;) {
        progress = false;
        for (const std::shared_ptr<ChannelState>& state : pending_channels) {
            if (!gpu.IsPoweredOn()) {
                return;
            }
            if (state->dma_pusher->HasPendingAcquire() && state->dma_pusher->CanResumeAcquire()) {
                Dispatch(*state);
                progress = true;
            }
        }
    }
    std::erase_if(pending_channels, [](const std::shared_ptr<ChannelState>& state) {
        return !state->dma_pusher->HasPendingAcquire();
    });
}

void Scheduler::DeclareChannel(std::shared_ptr<ChannelState> new_channel) {
    int32_t channel = new_channel->bind_id;
    std::unique_lock lk(scheduling_guard);
    channels.emplace(channel, new_channel);
}

} // namespace Tegra::Control
