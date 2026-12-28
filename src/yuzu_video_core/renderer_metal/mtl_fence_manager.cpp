// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>

#include "yuzu_video_core/renderer_metal/mtl_fence_manager.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"

namespace Metal {

bool NullQueryCache::HasUncommittedFlushes() const noexcept {
    if (scheduler == nullptr || last_occlusion_tick == nullptr ||
        pending_occlusion_count == nullptr || occlusion_needs_fence == nullptr) {
        return false;
    }
    if (pending_occlusion_count->load(std::memory_order_acquire) == 0 ||
        !occlusion_needs_fence->load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t tick = last_occlusion_tick->load(std::memory_order_acquire);
    // Stay true both while tick is still unsubmitted (tick >= CurrentTick()) and while an
    // earlier Flush() already submitted it (tick < CurrentTick()) but the GPU has not yet
    // retired it (!IsFree(tick)). Otherwise FenceManager stubs the fence and runs
    // ResolveOcclusionQueries(false) before completion, dropping the callback and stranding
    // m_pending_occlusion + PROT_NONE.
    return tick != 0 && (tick >= scheduler->CurrentTick() || !scheduler->IsFree(tick));
}

void NullQueryCache::CommitAsyncFlushes() noexcept {
    if (occlusion_needs_fence != nullptr) {
        occlusion_needs_fence->store(false, std::memory_order_release);
    }
}

} // namespace Metal
