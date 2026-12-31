// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <span>

#include "nxemu-video/video_settings.h"
#include <cstdint>
#include "yuzu_video_core/buffer_cache/usage_tracker.h"
#include "yuzu_video_core/ir/buffer_access.h"

namespace VideoCommon {

/// What the buffer and the texture caches ask of the scheduler and the staging pool, the same on
/// every host. Traits names the classes of the host.
template <class Traits>
class HostRuntimeCore {
protected:
    using Scheduler = typename Traits::Scheduler;
    using StagingBufferPool = typename Traits::StagingBufferPool;
    using StagingBufferRef = typename Traits::StagingBufferRef;
    using MemoryUsage = typename Traits::MemoryUsage;

public:
    explicit HostRuntimeCore(Scheduler& scheduler_, StagingBufferPool& staging_pool_)
        : scheduler{scheduler_}, staging_pool{staging_pool_} {}

    /// The tick that ends once the GPU has done everything recorded so far
    [[nodiscard]] uint64_t CurrentTick() const noexcept {
        return scheduler.CurrentTick();
    }
    [[nodiscard]] bool IsFree(uint64_t tick) const {
        return scheduler.IsFree(tick);
    }
    void Wait(uint64_t tick) {
        scheduler.Wait(tick);
    }
    void Flush() {
        scheduler.Flush();
    }
    void Finish() {
        scheduler.Finish();
    }
    void FinishMidDraw() {
        staging_pool.FinishMidDraw();
    }

    [[nodiscard]] StagingBufferRef UploadStagingBuffer(size_t size) {
        return staging_pool.Request(size, MemoryUsage::Upload);
    }
    /// To copy the same zeros many times. A runtime can keep them where the GPU reads them fastest.
    [[nodiscard]] StagingBufferRef ZeroStagingBuffer(size_t size) {
        const StagingBufferRef staging = UploadStagingBuffer(size);
        std::memset(staging.mapped_span.data(), 0, size);
        return staging;
    }
    [[nodiscard]] StagingBufferRef DownloadStagingBuffer(size_t size, bool deferred = false) {
        return staging_pool.Request(size, MemoryUsage::Download, deferred);
    }
    /// The caches only give back readbacks they waited for and copied to guest memory
    void FreeDeferredStagingBuffer(StagingBufferRef& ref) {
        staging_pool.FreeCompleted(ref);
    }

    /// Whether an upload can run ahead of the commands recorded so far
    template <class Buffer>
    [[nodiscard]] bool CanReorderUpload(const Buffer& buffer,
                                        std::span<const IR::BufferCopy> copies) const {
        return !videoSettings.disable_buffer_reorder && CanMoveUploadAhead(buffer, copies);
    }

    template <class Buffer>
    void MarkHostWrite(const Buffer& buffer) {
        scheduler.MarkBufferWrite(buffer.Handle());
    }

    /// Whether the commands recorded since the last submission write the buffer
    template <class Buffer>
    [[nodiscard]] bool IsHostWritten(const Buffer& buffer) const {
        return scheduler.IsBufferWritten(buffer.Handle());
    }

    /// Ends the pass before a draw samples an image the pass wrote: on a tiler these writes are
    /// still in tile memory until then.
    void BarrierFeedbackLoop() {
        scheduler.RequestOutsideRenderPassOperationContext();
    }

    /// Changes each time render target writes become visible to sampled reads
    [[nodiscard]] uint64_t AttachmentBarrierTick() const noexcept {
        return scheduler.RenderPassEndTick();
    }

    /// The guest wants to read what the open pass wrote. The pass ends only when a draw does.
    void DeferReadBarrier() noexcept {
        read_barrier_tick = scheduler.RenderPassEndTick();
    }
    [[nodiscard]] bool IsReadBarrierPending() const noexcept {
        return read_barrier_tick == scheduler.RenderPassEndTick();
    }

    Scheduler& scheduler;
    StagingBufferPool& staging_pool;

private:
    uint64_t read_barrier_tick{~uint64_t{0}};
};

/// Device buffers that image conversions copy through, one for each power of two. A buffer leaves
/// once it was not used for a while and the GPU is done with it.
template <class Buffer>
class TemporaryBuffers {
public:
    static constexpr uint64_t MAX_UNUSED_FRAMES = 300;

    /// Null when create fails. create(size) makes a buffer, last_use is the tick to wait for.
    template <class Create>
    [[nodiscard]] Buffer* Get(size_t needed_size, uint64_t last_use, Create&& create) {
        const size_t level = static_cast<size_t>(std::bit_width(needed_size - 1));
        if (level >= slots.size()) {
            return nullptr;
        }
        Slot& slot = slots[level];
        if (!slot.buffer) {
            slot.buffer = create(size_t{1} << level);
            if (!slot.buffer) {
                return nullptr;
            }
        }
        slot.tick = last_use;
        slot.frame = frame;
        return &slot.buffer;
    }

    /// Ends a frame. retire(buffer) runs before a buffer is destroyed.
    template <class IsFree, class Retire>
    void TickFrame(IsFree&& is_free, Retire&& retire) {
        ++frame;
        for (Slot& slot : slots) {
            if (slot.buffer && frame - slot.frame >= MAX_UNUSED_FRAMES && is_free(slot.tick)) {
                retire(slot.buffer);
                slot = {};
            }
        }
    }

private:
    struct Slot {
        Buffer buffer{};
        uint64_t tick{};
        uint64_t frame{};
    };

    std::array<Slot, 8 * sizeof(size_t)> slots{};
    uint64_t frame{};
};

} // namespace VideoCommon
