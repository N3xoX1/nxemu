// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <memory>

#include <cstdint>
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class PassProfile;
class MasterSemaphore;

class GpuTimer {
public:
    explicit GpuTimer(const Device& device, const MasterSemaphore& master_semaphore);
    ~GpuTimer();

#ifdef NXEMU_VK_PASS_PROFILE
    void StartWorker();
    static void NextFrame();
    void BeginProfile(vk::CommandBuffer cmdbuf, vk::CommandBuffer& main);
#endif
    void Begin(vk::CommandBuffer cmdbuf);
    void End(vk::CommandBuffer cmdbuf, uint64_t tick);

private:
    static constexpr uint32_t PAIRS = 256;

    bool Create();
    void Collect();

    const Device& device;
    const MasterSemaphore& master_semaphore;
    vk::QueryPool pool;
#ifdef NXEMU_VK_PASS_PROFILE
    std::unique_ptr<PassProfile> profile;
#endif
    bool unsupported = false;
    double period = 0.0;
    uint64_t mask = 0;
    std::array<uint64_t, PAIRS> ticks{};
    uint32_t head = 0;
    uint32_t tail = 0;
    bool open = false;
    uint64_t last_end = 0;
};

} // namespace Vulkan
