// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/metal_common/metal_wrapper.h"
#include "yuzu_video_core/query_cache/query_cache_base.h"
#include "yuzu_video_core/renderer_metal/mtl_buffer_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_index_pass.h"
#include "yuzu_video_core/renderer_metal/mtl_render_pass_state.h"

namespace Tegra {
class MemoryManager;
namespace Engines {
class Maxwell3D;
}
} // namespace Tegra

namespace VideoCore {
class RasterizerInterface;
}

namespace VideoCommon {
class StreamerInterface;
}

namespace Metal {

class Device;
class Scheduler;
class StagingBufferPool;

struct QueryCacheRuntimeImpl;

class QueryCacheRuntime {
public:
    static constexpr uint32_t NO_VISIBILITY_SLOT = ~0u;

    using XfbReadCallback = std::function<uint64_t(VideoCommon::QueryType, uint32_t)>;
    using XfbResetCallback = std::function<void(VideoCommon::QueryType)>;

    explicit QueryCacheRuntime(VideoCore::RasterizerInterface* rasterizer,
                               Tegra::MaxwellDeviceMemoryManager& device_memory,
                               BufferCache& buffer_cache, const Device& device,
                               Scheduler& scheduler, StagingBufferPool& staging_pool);
    ~QueryCacheRuntime();

    template <typename SyncValuesType>
    void SyncValues(std::span<SyncValuesType> values, MTL::Buffer* base_src_buffer = nullptr);

    void Barriers(bool is_prebarrier);

    void EndHostConditionalRendering();

    void PauseHostConditionalRendering();

    void ResumeHostConditionalRendering();

    bool HostConditionalRenderingCompareValue(VideoCommon::LookupData object_1, bool qc_dirty);

    bool HostConditionalRenderingCompareValues(VideoCommon::LookupData object_1,
                                               VideoCommon::LookupData object_2, bool qc_dirty,
                                               bool equal_check);

    VideoCommon::StreamerInterface* GetStreamerInterface(VideoCommon::QueryType query_type);

    void Bind3DEngine(Tegra::Engines::Maxwell3D* maxwell3d);
    void SetCurrentPredicate(const VideoCommon::IR::Predicate& predicate) noexcept;

    void SetXfbCallbacks(XfbReadCallback read_cb, XfbResetCallback reset_cb);

    [[nodiscard]] bool IsZPassEnabled() const noexcept;
    void BeginPassVisibility(RenderPassState& pass);
    void PrepareCountingSlot();
    [[nodiscard]] uint32_t CountingSlot();
    void NoteVisibilitySlotTick(uint32_t slot, uint64_t tick);

    void ClearGpuPredicate() noexcept;
    [[nodiscard]] bool HasActiveGpuPredicate(const void* engine) const noexcept;
    [[nodiscard]] bool IsGpuPredicateCpuResolved() const noexcept;
    [[nodiscard]] bool GpuPredicateCpuResult() const noexcept;
    [[nodiscard]] bool IsGpuPredicateFromBuffer() const noexcept;
    [[nodiscard]] uint64_t GpuPredicateWaitTick() const noexcept;
    [[nodiscard]] bool EvaluateGpuPredicateOnCpu(Tegra::MemoryManager* gpu_memory,
                                                 const void* engine,
                                                 const std::function<void(DAddr, uint64_t)>& flush_queries);
    [[nodiscard]] PatchedIndirect MakePredicatedDraw(const DrawParams& params);

private:
    friend struct QueryCacheRuntimeImpl;
    std::unique_ptr<QueryCacheRuntimeImpl> impl;
};

struct QueryCacheParams {
    using RuntimeType = Metal::QueryCacheRuntime;
};

using QueryCache = VideoCommon::QueryCacheBase<QueryCacheParams>;

} // namespace Metal
