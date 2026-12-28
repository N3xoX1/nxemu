// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "yuzu_video_core/fence_manager.h"
#include "yuzu_video_core/renderer_metal/mtl_buffer_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"

namespace Metal {

/// Lightweight query-cache bridge for FenceManager. Tracks pending occlusion queries
/// that still need a real GPU fence to submit and/or wait for completion before
/// ResolveOcclusionQueries(false) runs.
class NullQueryCache {
public:
    void BindOcclusionState(const Scheduler* scheduler_,
                            const std::atomic<uint64_t>* last_occlusion_tick_,
                            const std::atomic<uint32_t>* pending_occlusion_count_,
                            std::atomic<bool>* occlusion_needs_fence_) noexcept {
        scheduler = scheduler_;
        last_occlusion_tick = last_occlusion_tick_;
        pending_occlusion_count = pending_occlusion_count_;
        occlusion_needs_fence = occlusion_needs_fence_;
    }

    [[nodiscard]] bool HasUncommittedFlushes() const noexcept;
    [[nodiscard]] bool HasUnfencedReports() const noexcept {
        return HasUncommittedFlushes();
    }
    static void PrepareAsyncFlushes() {}
    static void PopAsyncFlushes() {}
    void CommitAsyncFlushes() noexcept;

private:
    const Scheduler* scheduler{};
    const std::atomic<uint64_t>* last_occlusion_tick{};
    const std::atomic<uint32_t>* pending_occlusion_count{};
    std::atomic<bool>* occlusion_needs_fence{};
};

struct FenceManagerParams {
    using SchedulerType = Scheduler;
    using BufferCacheType = BufferCache;
    using TextureCacheType = TextureCache;
    using QueryCacheType = NullQueryCache;
};

using FenceManager = VideoCommon::FenceManager<FenceManagerParams>;

} // namespace Metal
