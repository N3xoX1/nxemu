// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

enum class MemoryUsage {
    DeviceLocal,
    Upload,
    Download,
    Stream,
};

template <typename F>
void ForEachDeviceLocalHostVisibleHeap(const Device&, F&&) {}

class MemoryAllocator {
public:
    vk::Buffer CreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage);

    vk::Buffer TryCreateBuffer(const VkBufferCreateInfo& ci, MemoryUsage usage) {
        return CreateBuffer(ci, usage);
    }
};

} // namespace Vulkan
