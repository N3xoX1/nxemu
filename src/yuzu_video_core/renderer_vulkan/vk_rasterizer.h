// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>

#include <boost/container/static_vector.hpp>

#include "yuzu_video_core/accelerate_dma.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/rasterizer_core.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_fence_manager.h"
#include "yuzu_video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_query_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Core {
class System;
}

namespace Core::Frontend {
class EmuWindow;
}

namespace Tegra {


} // namespace Tegra

namespace Vulkan {

struct FramebufferTextureInfo;

class Device;
class StateTracker;

class AccelerateDMA final
    : public VideoCommon::AccelerateDMACore<AccelerateDMA, BufferCache, TextureCache, Scheduler> {
public:
    using AccelerateDMACore::AccelerateDMACore;

    struct CopyScope {
        explicit CopyScope(Scheduler&) {}
    };
    static constexpr bool COPIES_IMAGES = true;

    /// A packed depth-stencil download copies whole 32-bit texels row by row: the rows must be
    /// texel-aligned, else the copy is left to the CPU path.
    [[nodiscard]] static bool AcceptsImageRows(const Image& image,
                                               const VideoCommon::IR::ImageCopy& copy,
                                               const VideoCommon::IR::BufferOperand& buffer,
                                               const VideoCommon::IR::ImageOperand& operand);
    [[nodiscard]] static bool AcceptsImageCopy(const Image& image,
                                               const VideoCommon::BufferImageCopy& copy,
                                               uint64_t buffer_size);
    static void MarkCopied(Buffer&) {}
};

class RasterizerVulkan final : public VideoCommon::RasterizerCore<RasterizerVulkan> {
public:
    explicit RasterizerVulkan(Core::Frontend::EmuWindow& emu_window_, Tegra::GPU& gpu_,
                              Tegra::MaxwellDeviceMemoryManager& device_memory_,
                              const Device& device_, MemoryAllocator& memory_allocator_,
                              StateTracker& state_tracker_, Scheduler& scheduler_);
    ~RasterizerVulkan() override;
    void WaitForShaderBuilds() { pipeline_cache.WaitForBuilds(); }
    void SetWaitingForScene(bool waiting) noexcept { pipeline_cache.SetWaitingForScene(waiting); }

    void Draw(bool is_indexed, uint32_t instance_count) override;
    bool DrawIndirect() override;
    /// True when DrawIndirect never returns false for an indexed draw, whatever the pipeline
    bool SupportsNativeIndexedIndirect() const;
    void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) override;
    void Clear(const VideoCommon::IR::ClearCommand&) override;
    void DispatchCompute(const VideoCommon::IR::ComputeCommand& command) override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(const VideoCommon::IR::QueryCommand&) override;
    std::optional<uint32_t> PendingSemaphoreValue(GPUVAddr addr) override;
    bool HasPendingResult(DAddr addr, uint64_t size) override;
    void GpuWrittenResults(DAddr addr, uint64_t size,
                           std::vector<std::pair<DAddr, uint64_t>>& ranges) override;
    bool IsCachedOnlyForQueryResults(DAddr addr, uint64_t size) const;
    void WaitInPlaceReads(DAddr addr, uint64_t size) override;
    void ServiceInPlaceWaits() override;
    void StopInPlaceWaits() override;
    void SignalReference() override;
    void ReleaseDrawLocks() override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;
    bool AccelerateConditionalRendering() override;
    bool TryFlushQueryResults(DAddr addr, uint64_t size) override;




    std::optional<FramebufferTextureInfo> AccelerateDisplay(const Tegra::FramebufferConfig& config,
                                                            DAddr framebuffer_addr,
                                                            uint32_t pixel_stride);

private:
    friend class VideoCommon::RasterizerCore<RasterizerVulkan>;

    // What RasterizerCore asks
    // clang-format off
    [[nodiscard]] Tegra::GPU& Gpu() noexcept { return gpu; }
    [[nodiscard]] Tegra::MaxwellDeviceMemoryManager& DeviceMemory() const noexcept { return device_memory; }
    [[nodiscard]] VideoCommon::Coherence::Manager& CoherenceManager() noexcept { return coherence_manager; }
    [[nodiscard]] VideoCommon::Coherence::ManagerMode CoherenceMode() const noexcept { return coherence_mode; }
    [[nodiscard]] VideoCommon::ResourceLifetimeManager& Lifetime() noexcept { return lifetime_manager; }
    [[nodiscard]] Scheduler& GpuScheduler() noexcept { return scheduler; }
    [[nodiscard]] StagingBufferPool& Staging() noexcept { return staging_pool; }
    [[nodiscard]] TextureCache& Textures() noexcept { return texture_cache; }
    [[nodiscard]] const TextureCache& Textures() const noexcept { return texture_cache; }
    [[nodiscard]] BufferCache& Buffers() noexcept { return buffer_cache; }
    [[nodiscard]] const BufferCache& Buffers() const noexcept { return buffer_cache; }
    [[nodiscard]] PipelineCache& Pipelines() noexcept { return pipeline_cache; }
    [[nodiscard]] FenceManager& Fences() noexcept { return fence_manager; }
    [[nodiscard]] AccelerateDMA& DmaEngine() noexcept { return accelerate_dma; }
    // clang-format on
    static constexpr bool FLUSH_AREAS_INCLUDE_BUFFERS = false;

    void FlushQueryResults(DAddr addr, uint64_t size) {
        query_cache.FlushRegion(addr, size);
    }
    [[nodiscard]] bool HasUnwrittenQueryResults(DAddr addr, uint64_t size) {
        return query_cache.IsRegionGpuModified(addr, size);
    }
    void DropQueryResults(DAddr addr, uint64_t size) {
        query_cache.InvalidateRegion(addr, size);
    }
    void DropQueryResultsOnCpuWrite(DAddr addr, uint64_t size) {
        query_cache.InvalidateRegion(addr, size, /*deferred_payloads_only=*/true);
    }
    [[nodiscard]] bool ProtectsQueryResults(DAddr addr, uint64_t size) const {
        return query_cache.AwaitsProtectedResult(addr, size);
    }
    [[nodiscard]] bool HoldsQueryResultPage(DAddr page) const {
        return query_cache.HoldsResultPage(page);
    }

    void OnCpuWriteOutsideBuffers(DAddr addr, uint64_t size);
    void PrepareGuestSignal() {}
    void OnChannelCreated(Tegra::Control::ChannelState& channel) {
        query_cache.CreateChannel(channel);
    }
    void OnChannelBound(Tegra::Control::ChannelState& channel);
    void BeforeChannelReleased(int32_t channel_id) {
        query_cache.EraseChannel(channel_id);
    }
    void OnFrameEnd();
    void AfterFrameEnd() {
        query_cache.ReleaseIdleResultPages();
    }

    static constexpr size_t MAX_TEXTURES = 192;
    static constexpr size_t MAX_IMAGES = 48;
    static constexpr size_t MAX_IMAGE_VIEWS = MAX_TEXTURES + MAX_IMAGES;

    /// Where the arguments of a draw are: in its blocks or in a buffer the GPU reads
    enum class DrawArguments { Direct, Indirect };

    /// For the draw of ir_draw
    template <typename Func>
    void PrepareDraw(DrawArguments arguments, Func&&);

    [[nodiscard]] bool OthersWaitForDrawLocks() const noexcept;

    void DrawVtgAsCompute(const GraphicsPipeline* pipeline);

    void FlushWork(const VideoCommon::IR::DrawBlocks* draw);

    /// Before anything that reads or clears the dirty flags: the changes of the blocks
    /// set them instead of the register writes
    void TakeBlockChanges();

    // Dynamic state of a draw (vk_draw_state.cpp)
    void UpdateDynamicStates(const VideoCommon::IR::DrawBlocks& blocks);
    void UpdateViewportsState(const VideoCommon::IR::DrawBlocks& blocks);
    void UpdateScissorsState(const VideoCommon::IR::ViewportsBlock& block);
    void UpdateDepthBiasEnable(const VideoCommon::IR::RasterBlock& raster,
                               VideoCommon::IR::Topology topology);
    void UpdateStencilFaces(const VideoCommon::IR::DepthStencilBlock& block);
    void UpdateBlending(const VideoCommon::IR::DrawBlocks& blocks);
    void RefreshVertexInput(const VideoCommon::IR::VertexInputBlock& input,
                            const VideoCommon::IR::VertexBuffersBlock& buffers);
    /// Viewport depths include the offset: a new one means new viewports
    void SetDepthCompareOffset(float offset);
    void HandleTransformFeedback(const VideoCommon::IR::DrawBlocks& blocks);

    /// Host format of each guest vertex attribute type and size, VK_FORMAT_UNDEFINED until first used
    std::array<VkFormat, 1024> vertex_format_cache{};

    Tegra::GPU& gpu;
    Tegra::MaxwellDeviceMemoryManager& device_memory;

    const Device& device;
    const bool has_dynamic_vertex_input;
    const bool track_depth_bias_topology;
    const VideoCommon::IR::DirtyState::Flags dynamic_mask;
    MemoryAllocator& memory_allocator;
    StateTracker& state_tracker;
    Scheduler& scheduler;
    VideoCommon::ResourceLifetimeManager lifetime_manager;
    VideoCommon::Coherence::ManagerMode coherence_mode =
        VideoCommon::Coherence::Manager::DefaultMode();
    VideoCommon::Coherence::Manager coherence_manager{
        coherence_mode == VideoCommon::Coherence::ManagerMode::Verify};

    StagingBufferPool staging_pool;
    VtgScratchAllocator indirect_scratch;
    /// Instances of the draw being prepared, zero when it cannot run its stages as compute
    uint32_t vtg_instance_count{};
    /// The next draw running its stages as compute reads its arguments from GPU memory
    bool vtg_indirect{};
    uint32_t vtg_indirect_instance_mask{};
    DescriptorPool descriptor_pool;
    GuestDescriptorQueue guest_descriptor_queue;
    ComputePassDescriptorQueue compute_pass_descriptor_queue;
    std::unique_ptr<IndirectCountPass> indirect_count_pass;
    BlitImageHelper blit_image;
    RenderPassCache render_pass_cache;

    TextureCacheRuntime texture_cache_runtime;
    TextureCache texture_cache;
    BufferCacheRuntime buffer_cache_runtime;
    BufferCache buffer_cache;
    QueryCacheRuntime query_cache_runtime;
    QueryCache query_cache;
    PipelineCache pipeline_cache;
    AccelerateDMA accelerate_dma;
    FenceManager fence_manager;

    boost::container::static_vector<uint32_t, MAX_IMAGE_VIEWS> image_view_indices;
    std::array<VideoCommon::ImageViewId, MAX_IMAGE_VIEWS> image_view_ids;
    boost::container::static_vector<VkSampler, MAX_TEXTURES> sampler_handles;

    /// Only between draws: a draw owns the locks it runs under
    bool draw_locks_kept{};
    uint32_t draws_under_locks{};
    static constexpr uint32_t MAX_DRAWS_UNDER_LOCKS = 64;

    void WaitInPlaceTick(uint64_t tick);
    /// Has the GPU thread submit `tick`, false when it stopped
    bool RequestInPlaceSubmit(uint64_t tick);

    std::mutex in_place_wait_mutex;
    std::condition_variable in_place_wait_cv;
    uint64_t in_place_submit_tick{};
    bool in_place_waits_stopped{};
    std::atomic<bool> in_place_submit_requested{};

    /// Lets the open pass go on after a guest barrier when the next draws can tell whether they
    /// need it to end. False when it has to end now.
    [[nodiscard]] bool KeepPassAtBarrier();
    /// Source stages ordered by a guest wait for idle.
    [[nodiscard]] VkPipelineStageFlags IdleBarrierStages() const noexcept;
    /// Records the barrier of a guest wait for idle.
    void IdleBarrier(bool publish_writes);

    VkPipelineStageFlags image_write_stages{};
    /// What the dispatch being recorded reads and writes. Kept here as it is large.
    ComputeDispatchAccesses compute_accesses{};
    /// Graphics shaders wrote to buffers or images since the last idle barrier
    bool has_storage_writes{};
    VideoCommon::IR::BlockId previous_targets{};
    uint32_t draw_counter = 0;
    float depth_compare_offset = 0.0f;
};

} // namespace Vulkan
