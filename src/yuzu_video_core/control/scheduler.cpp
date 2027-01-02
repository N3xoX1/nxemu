// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <memory>
#include <utility>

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
    std::shared_ptr<ChannelState> channel_state = FindChannel(channel);
    ASSERT(channel_state);
    // The list keeps every channel alive, so the queued command can hold a plain pointer
    gpu.BackQueue().Push([this, bound = channel_state.get()] { gpu.BindChannel(*bound); },
                         VideoCommon::GPUThread::BackQueue::Writes::Nothing);
    channel_state->dma_pusher->Push(std::move(entries));
    channel_state->dma_pusher->DispatchCalls();
}

void Scheduler::DeclareChannel(std::shared_ptr<ChannelState> new_channel) {
    int32_t channel = new_channel->bind_id;
    std::scoped_lock lk(channels_guard);
    channels.emplace(channel, std::move(new_channel));
}

std::shared_ptr<ChannelState> Scheduler::FindChannel(int32_t channel) const {
    std::scoped_lock lk(channels_guard);
    const std::unordered_map<int32_t, std::shared_ptr<ChannelState>>::const_iterator it = channels.find(channel);
    return it != channels.end() ? it->second : nullptr;
}

std::vector<std::shared_ptr<ChannelState>> Scheduler::Channels() const {
    std::vector<std::shared_ptr<ChannelState>> result;
    {
        std::scoped_lock lk(channels_guard);
        result.reserve(channels.size());
        for (const std::pair<const int32_t, std::shared_ptr<ChannelState>>& entry : channels) {
            result.push_back(entry.second);
        }
    }
    std::ranges::sort(result, {}, [](const std::shared_ptr<ChannelState>& channel) {
        return channel->bind_id;
    });
    return result;
}

} // namespace Tegra::Control
