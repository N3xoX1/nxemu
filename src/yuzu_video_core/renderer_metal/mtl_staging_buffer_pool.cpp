// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>

#include "common/literals.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"

template class VideoCommon::StagingBufferPool<Metal::StagingBufferPool,
                                              Metal::StagingBufferPoolTraits>;

namespace Metal {

using namespace Common::Literals;

namespace {

/// Size of the linear stream buffer used for small, short-lived requests.
/// On Apple Silicon unified memory this stays permanently faulted in IOAccelerator;
/// 32 MiB (2 MiB x 16 sync regions) saves 96 MiB vs 128 MiB while larger spikes use
/// the bucketed cache and retire cleanly after use.
constexpr size_t STREAM_BUFFER_SIZE = 32_MiB;

} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Device& device_, MemoryAllocator& memory_allocator_,
                                     Scheduler& scheduler_)
    : Base{scheduler_}, device{device_}, memory_allocator{memory_allocator_} {
    Owned<MTL::Buffer> buffer =
        memory_allocator.CreateBuffer(STREAM_BUFFER_SIZE, MemoryUsage::Stream);
    if (!buffer) {
        throw Exception("Failed to allocate the staging stream buffer");
    }
    buffer->setLabel(MTLSTR("nxemu stream buffer"));
    const uint64_t gpu_address = buffer->gpuAddress();
    const std::span<uint8_t> mapped = MemoryAllocator::Map(buffer.get());
    if (mapped.empty()) {
        throw Exception("Staging stream buffer is not host visible");
    }
    SetStreamBuffer(StagingBuffer{std::move(buffer), gpu_address}, mapped, STREAM_BUFFER_SIZE);
}

StagingBufferPool::~StagingBufferPool() = default;

StagingBuffer StagingBufferPool::Allocate(size_t bytes, MemoryUsage usage,
                                          std::span<uint8_t>& mapped) {
    Owned<MTL::Buffer> buffer = memory_allocator.CreateBuffer(bytes, usage);
    if (!buffer) {
        return {};
    }
    buffer->setLabel(MTLSTR("nxemu staging buffer"));
    mapped = MemoryAllocator::Map(buffer.get());
    if (mapped.empty() && usage != MemoryUsage::DeviceLocal) {
        device.RemoveResidentAllocation(buffer.get());
        device.CommitResidency();
        // Upload and Download buffers must be host visible or they are useless.
        throw Exception("Staging buffer is not host visible");
    }
    const uint64_t gpu_address = buffer->gpuAddress();
    return {std::move(buffer), gpu_address};
}

void StagingBufferPool::OnFree(StagingBuffer& buffer) {
    // Before the buffer is destroyed: publishing a residency set that points at a destroyed
    // buffer faults the GPU, and one that keeps it pins its memory for the whole session.
    device.RemoveResidentAllocation(buffer.buffer.get());
}

void StagingBufferPool::ThrowOutOfMemory(size_t size, MemoryUsage usage) {
    LOG_CRITICAL(Render_Metal, "No memory for a {} byte staging buffer (usage {})", size,
                 static_cast<uint32_t>(usage));
    throw Exception("Failed to allocate a staging buffer");
}

bool StagingBufferPool::SharesSystemMemory() const {
    return memory_allocator.PrefersDirectUpload();
}

} // namespace Metal
