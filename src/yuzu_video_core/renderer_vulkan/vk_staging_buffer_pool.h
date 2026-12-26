// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <climits>
#include <vector>

#include <array>
#include <cstdint>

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

class StagingBufferPool {
public:
    static constexpr size_t NUM_SYNCS = 16;

    explicit StagingBufferPool(const Device& device, MemoryAllocator& memory_allocator,
                               Scheduler& scheduler);
    ~StagingBufferPool();

    StagingBufferRef Request(size_t size, MemoryUsage usage, bool deferred = false);

    /// Frees a deferred buffer that commands up to the current tick may still use.
    void FreeDeferred(const StagingBufferRef& ref);

    /// Frees a deferred buffer for immediate reuse. The GPU must have completed every command
    /// that uses it, and the CPU must be done reading it.
    void FreeCompleted(const StagingBufferRef& ref);

    [[nodiscard]] VkBuffer StreamBuf() const noexcept {
        return *stream_buffer;
    }

    void TickFrame();

    /// Waits for the GPU and frees every staging buffer it is done with (out of memory).
    void ReleaseMemory();

    [[nodiscard]] bool IsOverBudget() const;

    /// Every command that uses a handed out buffer must be recorded.
    void SubmitAndRelease();

private:
    struct StreamBufferCommit {
        size_t upper_bound;
        uint64_t tick;
    };

    struct StagingBuffer {
        vk::Buffer buffer;
        std::span<uint8_t> mapped_span;
        MemoryUsage usage;
        uint32_t log2_level;
        uint64_t index;
        uint64_t tick = 0;
        uint64_t frame = 0;
        bool deferred{};

        StagingBufferRef Ref() const noexcept {
            return {
                .buffer = *buffer,
                .offset = 0,
                .mapped_span = mapped_span,
                .usage = usage,
                .log2_level = log2_level,
                .index = index,
            };
        }
    };

    struct StagingBuffers {
        std::vector<StagingBuffer> entries;
        /// Entries before this index were in use while the GPU had completed scan_tick
        size_t scan_index = 0;
        uint64_t scan_tick = 0;
    };

    /// Frames a free buffer stays cached without being requested.
    static constexpr uint64_t IDLE_FRAMES = 60;
    /// Oversized temporary buffers should not stay resident as long as the
    /// small buffers that are routinely reused every few frames.
    static constexpr uint64_t LARGE_IDLE_FRAMES = 30;
    static constexpr size_t LARGE_BUFFER_BYTES = 64ULL << 20;

    static constexpr size_t MAX_SUBMISSION_BYTES_INTEGRATED = 128ULL << 20;
    static constexpr size_t MAX_HELD_BYTES_INTEGRATED = 256ULL << 20;

    static constexpr size_t NUM_LEVELS = sizeof(size_t) * CHAR_BIT;
    using StagingBuffersCache = std::array<StagingBuffers, NUM_LEVELS>;

    /// Returns the position of the buffer in its level.
    size_t ReleaseDeferred(const StagingBufferRef& ref, uint64_t tick);

    StagingBufferRef GetStreamBuffer(size_t size);

    bool AreRegionsActive(size_t region_begin, size_t region_end) const;

    StagingBufferRef GetStagingBuffer(size_t size, MemoryUsage usage, bool deferred = false);

    std::optional<StagingBufferRef> TryGetReservedBuffer(size_t size, MemoryUsage usage,
                                                         bool deferred);

    StagingBufferRef CreateStagingBuffer(size_t size, MemoryUsage usage, bool deferred);

    void CountHandOut(uint32_t log2);

    static size_t HeldBytes(const StagingBuffersCache& cache);
    size_t HeldBytes() const;
    void RecountHeldBytes();

    StagingBuffersCache& GetCache(MemoryUsage usage);

    void ReleaseCache(MemoryUsage usage);

    /// Frees every staging buffer the GPU is done with, of every kind (out of memory).
    void ReleaseIdleBuffers();

    void ReleaseLevel(StagingBuffersCache& cache, size_t log2);
    size_t Region(size_t iter) const noexcept {
        return iter / region_size;
    }

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;

    vk::Buffer stream_buffer;
    std::span<uint8_t> stream_pointer;
    VkDeviceSize stream_buffer_size;
    VkDeviceSize region_size;

    size_t iterator = 0;
    size_t used_iterator = 0;
    size_t free_iterator = 0;
    std::array<uint64_t, NUM_SYNCS> sync_ticks{};

    StagingBuffersCache device_local_cache;
    StagingBuffersCache upload_cache;
    StagingBuffersCache download_cache;

    uint64_t frame = 0;
    uint64_t submission_tick = 0;
    size_t submission_bytes = 0;
    size_t held_bytes = 0;
    size_t held_after_release = 0;
    uint64_t buffer_index = 0;
    uint64_t unique_ids{};
};

} // namespace Vulkan
