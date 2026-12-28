// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <limits>
#include <span>

#include "yuzu_video_core/host_runtime_core.h"
#include "yuzu_video_core/staging_buffer_pool.h"
#include <cstdint>
#include <array>
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

struct StagingBufferRef {
    VkBuffer buffer;
    VkDeviceSize offset;
    std::span<uint8_t> mapped_span;
    MemoryUsage usage;
    uint32_t log2_level;
    uint64_t index;
};

struct StagingBufferPoolTraits {
    using Buffer = vk::Buffer;
    using Ref = StagingBufferRef;
    using Usage = MemoryUsage;
    using Scheduler = Vulkan::Scheduler;
    using Mutex = VideoCommon::NullMutex;

    static constexpr uint64_t TICK_MARGIN = 0;
    static constexpr uint64_t IDLE_FRAMES = 60;
    static constexpr uint64_t LARGE_IDLE_FRAMES = 30;
    static constexpr size_t MAX_FREES_PER_FRAME = std::numeric_limits<size_t>::max();
};

class StagingBufferPool final
    : public VideoCommon::StagingBufferPool<StagingBufferPool, StagingBufferPoolTraits> {
    using Base = VideoCommon::StagingBufferPool<StagingBufferPool, StagingBufferPoolTraits>;
    friend Base;

public:
    explicit StagingBufferPool(const Device& device, MemoryAllocator& memory_allocator,
                               Scheduler& scheduler);
    ~StagingBufferPool();

    [[nodiscard]] VkBuffer StreamBuf() const noexcept {
        return *GetStream();
    }

private:
    [[nodiscard]] vk::Buffer Allocate(size_t bytes, MemoryUsage usage, std::span<uint8_t>& mapped);
    void OnFree(vk::Buffer&) noexcept {}
    [[nodiscard]] static StagingBufferRef MakeRef(const vk::Buffer& buffer, size_t offset,
                                                  std::span<uint8_t> mapped_span, MemoryUsage usage,
                                                  uint32_t log2_level, uint64_t index) noexcept {
        return {
            .buffer = *buffer,
            .offset = static_cast<VkDeviceSize>(offset),
            .mapped_span = mapped_span,
            .usage = usage,
            .log2_level = log2_level,
            .index = index,
        };
    }
    [[noreturn]] static void ThrowOutOfMemory(size_t size, MemoryUsage usage);
    [[nodiscard]] bool SharesSystemMemory() const;

    const Device& device;
    MemoryAllocator& memory_allocator;
    uint64_t buffer_index = 0;
};

/// The classes that the runtimes of the buffer and the texture caches share
struct HostRuntimeTraits {
    using Scheduler = Vulkan::Scheduler;
    using StagingBufferPool = Vulkan::StagingBufferPool;
    using StagingBufferRef = Vulkan::StagingBufferRef;
    using MemoryUsage = Vulkan::MemoryUsage;
};

} // namespace Vulkan

extern template class VideoCommon::StagingBufferPool<Vulkan::StagingBufferPool,
                                                     Vulkan::StagingBufferPoolTraits>;
