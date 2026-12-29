// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>
#include <span>

#include <cstdint>
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/host_runtime_core.h"
#include "yuzu_video_core/staging_buffer_pool.h"

namespace Metal {

class Device;
class Scheduler;

/// A borrowed region of a staging buffer.
struct StagingBufferRef {
    MTL::Buffer* buffer{};
    uint64_t offset{};
    uint64_t gpu_address{};
    std::span<uint8_t> mapped_span;
    MemoryUsage usage{};
    uint32_t log2_level{};
    uint64_t index{};
};

struct StagingBuffer {
    Owned<MTL::Buffer> buffer;
    uint64_t gpu_address{};

    explicit operator bool() const noexcept {
        return static_cast<bool>(buffer);
    }
};

struct StagingBufferPoolTraits {
    using Buffer = StagingBuffer;
    using Ref = StagingBufferRef;
    using Usage = MemoryUsage;
    using Scheduler = Metal::Scheduler;
    using Mutex = std::mutex;

    /// Flush() can run from another thread, or at a pass boundary, between a request and the
    /// recording of the commands that use it. Any more than one starves the pool.
    static constexpr uint64_t TICK_MARGIN = 1;
    static constexpr uint64_t IDLE_FRAMES = 36;
    static constexpr uint64_t LARGE_IDLE_FRAMES = 30;
    /// Taking a buffer out of the residency set has a cost: spread it after a spike
    static constexpr size_t MAX_FREES_PER_FRAME = 48;
};

/// On unified memory a staging copy is pure overhead. Callers that can write straight into the
/// destination should ask MemoryAllocator::PrefersDirectUpload and skip this pool. Still needed
/// for discrete GPUs and for readback.
class StagingBufferPool final
    : public VideoCommon::StagingBufferPool<StagingBufferPool, StagingBufferPoolTraits> {
    using Base = VideoCommon::StagingBufferPool<StagingBufferPool, StagingBufferPoolTraits>;
    friend Base;

public:
    explicit StagingBufferPool(const Device& device, MemoryAllocator& memory_allocator,
                               Scheduler& scheduler);
    ~StagingBufferPool();

    [[nodiscard]] MTL::Buffer* StreamBuffer() const noexcept {
        return GetStream().buffer.get();
    }

private:
    [[nodiscard]] StagingBuffer Allocate(size_t bytes, MemoryUsage usage, std::span<uint8_t>& mapped);
    void OnFree(StagingBuffer& buffer);
    [[nodiscard]] static StagingBufferRef MakeRef(const StagingBuffer& buffer, size_t offset,
                                                  std::span<uint8_t> mapped_span, MemoryUsage usage,
                                                  uint32_t log2_level, uint64_t index) noexcept {
        return {
            .buffer = buffer.buffer.get(),
            .offset = offset,
            .gpu_address = buffer.gpu_address + offset,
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
};

/// The classes that the runtimes of the buffer and the texture caches share
struct HostRuntimeTraits {
    using Scheduler = Metal::Scheduler;
    using StagingBufferPool = Metal::StagingBufferPool;
    using StagingBufferRef = Metal::StagingBufferRef;
    using MemoryUsage = Metal::MemoryUsage;
};

} // namespace Metal

extern template class VideoCommon::StagingBufferPool<Metal::StagingBufferPool,
                                                     Metal::StagingBufferPoolTraits>;
