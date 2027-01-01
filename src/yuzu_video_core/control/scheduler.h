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

    void DeclareChannel(std::shared_ptr<ChannelState> new_channel);

    /// The declared channel of this id, or null
    [[nodiscard]] std::shared_ptr<ChannelState> FindChannel(int32_t channel) const;

    /// Every declared channel, sorted by id
    [[nodiscard]] std::vector<std::shared_ptr<ChannelState>> Channels() const;

private:
    std::unordered_map<int32_t, std::shared_ptr<ChannelState>> channels;
    /// Services declare channels while the GPU thread runs commands. Held only to read or change
    /// the list: a command that is running can ask for it.
    mutable std::mutex channels_guard;
    std::mutex scheduling_guard;
    GPU& gpu;
};

} // namespace Control

} // namespace Tegra
