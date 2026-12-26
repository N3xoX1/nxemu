// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <vector>

#include <cstdint>
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

class PipelineStatistics {
public:
    explicit PipelineStatistics(const Device& device_);

    void Collect(VkPipeline pipeline);

    void Report() const;

private:
    struct Stats {
        uint64_t code_size{};
        uint64_t register_count{};
        uint64_t sgpr_count{};
        uint64_t vgpr_count{};
        uint64_t branches_count{};
        uint64_t basic_block_count{};
    };

    const Device& device;
    mutable std::mutex mutex;
    std::vector<Stats> collected_stats;
};

} // namespace Vulkan
