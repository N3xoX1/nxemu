// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "yuzu_video_core/dma_pusher.h"

namespace Tegra {

class GPU;

namespace Control {

struct ChannelState;

class Scheduler {
public:
    explicit Scheduler(GPU& gpu_);
    ~Scheduler();

    void Push(int32_t channel, CommandList&& entries);

    /// Runs the channels whose pending semaphore acquire is now met. GPU thread only, like Push.
    void ResumePendingChannels();

    [[nodiscard]] bool HasPendingChannels() const {
        return !pending_channels.empty();
    }

    void DeclareChannel(std::shared_ptr<ChannelState> new_channel);

private:
    void Dispatch(ChannelState& channel_state);

    std::unordered_map<int32_t, std::shared_ptr<ChannelState>> channels;
    std::vector<std::shared_ptr<ChannelState>> pending_channels;
    std::mutex scheduling_guard;
    GPU& gpu;
};

} // namespace Control

} // namespace Tegra
