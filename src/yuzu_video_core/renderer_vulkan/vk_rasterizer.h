// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>

#include <boost/container/static_vector.hpp>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/oot_network.h"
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

namespace Engines {
class Maxwell3D;
}

} // namespace Tegra

namespace Vulkan {

struct FramebufferTextureInfo;

class Device;
class StateTracker;

class AccelerateDMA : public VideoCore::AccelerateDMAInterface {
public:
    explicit AccelerateDMA(BufferCache& buffer_cache, TextureCache& texture_cache,
                           Scheduler& scheduler);

    bool BufferCopy(const VideoCommon::IR::BufferCopyCommand&) override;

    bool BufferClear(const VideoCommon::IR::BufferClearCommand&) override;

    bool ImageToBuffer(const VideoCommon::IR::ImageCopy& copy_info,
                       const VideoCommon::IR::ImageOperand& src,
                       const VideoCommon::IR::BufferOperand& dst) override;

    bool BufferToImage(const VideoCommon::IR::ImageCopy& copy_info,
                       const VideoCommon::IR::BufferOperand& src,
                       const VideoCommon::IR::ImageOperand& dst) override;

    bool ImageToImage(Tegra::MemoryManager& gpu_memory, const VideoCommon::IR::ImageCopy& copy_info,
                      const VideoCommon::IR::ImageOperand& src,
                      const VideoCommon::IR::ImageOperand& dst) override;

private:
    template <bool IS_IMAGE_UPLOAD>
    bool DmaBufferImageCopy(const VideoCommon::IR::ImageCopy& copy_info,
                            const VideoCommon::IR::BufferOperand& src,
                            const VideoCommon::IR::ImageOperand& dst);

    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    Scheduler& scheduler;
};

class RasterizerVulkan final : public VideoCore::RasterizerInterface,
                               protected VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
public:
    explicit RasterizerVulkan(Core::Frontend::EmuWindow& emu_window_, Tegra::GPU& gpu_,
                              Tegra::MaxwellDeviceMemoryManager& device_memory_,
                              const Device& device_, MemoryAllocator& memory_allocator_,
                              StateTracker& state_tracker_, Scheduler& scheduler_);
    ~RasterizerVulkan() override;
    void WaitForShaderBuilds() { pipeline_cache.WaitForBuilds(); }

    struct FrameDraws {
        uint32_t total;
        uint32_t skipped; ///< Skipped while their pipeline compiles
        bool new_render_targets; ///< Some image was drawn to for the first time
    };
    /// Returns the draws since the previous call
    FrameDraws TakeFrameDraws();

    void Draw(bool is_indexed, uint32_t instance_count) override;
    bool DrawIndirect() override;
    bool SupportsNativeIndexedIndirect() const override;
    void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) override;
    void Clear(const VideoCommon::IR::ClearCommand&) override;
    void DispatchCompute(const VideoCommon::IR::ComputeCommand& command) override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(const VideoCommon::IR::QueryCommand&) override;
    void BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr, uint32_t size) override;
    void DisableGraphicsUniformBuffer(size_t stage, uint32_t index) override;
    bool PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                         VideoCommon::UniformPrefetch& prefetch) override;
    uint64_t UniformPrefetchPosition() override;
    void ApplyUniformPrefetch(size_t stage, uint32_t index,
                              const VideoCommon::UniformPrefetch& prefetch) override;
    void ResetUniformPrefetch(uint64_t position) override;
    void FlushAll() override;
    void FlushRegion(DAddr addr, uint64_t size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void FlushNativeRegion(DAddr addr, uint64_t size) override;
    bool MayFlushSharedPage(DAddr addr, uint64_t size) override;
    bool MayHaveComputeWrites(DAddr addr, uint64_t size) override;
    uint64_t ComputeWriteEpoch() override;
    VideoCore::SharedPageAccess ObserveSharedPage(DAddr addr, uint64_t size) override;
    bool AwaitsProtectedDownload(DAddr addr, uint64_t size) override;
    bool AwaitsProtectedBufferDownload(DAddr addr, uint64_t size) override;
    bool HasReadCachedProtectedDownloads() const override;
    void WaitProtectedBufferDownloads(DAddr addr, uint64_t size) override;
    bool CommitReadbacksForEarlySignal() override;
    void DiscardReadbacksForEarlySignal(DAddr addr, uint64_t size) override;
    bool HasPendingResult(DAddr addr, uint64_t size) override;
    void GpuWrittenResults(DAddr addr, uint64_t size,
                           std::vector<std::pair<DAddr, uint64_t>>& ranges) override;
    void FlushRegionImpl(DAddr addr, uint64_t size, VideoCommon::CacheType which, bool native_read);
    bool MustFlushRegion(DAddr addr, uint64_t size,
                         VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    RasterizerDownloadArea GetFlushArea(DAddr addr, uint64_t size) override;
    void InvalidateRegion(DAddr addr, uint64_t size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void InnerConstBufferInvalidation(
        std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void OnCacheInvalidation(DAddr addr, uint64_t size) override;
    void OnCoarseCacheInvalidation(DAddr addr, uint64_t size) override;
    uint64_t OnCacheInvalidationAhead(DAddr addr, uint64_t size) override;
    bool OnCPUWrite(DAddr addr, uint64_t size) override;
    bool IsCachedOnlyForQueryResults(DAddr addr, uint64_t size) const override;
    bool IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size) const override;
    void WaitInPlaceReads(DAddr addr, uint64_t size) override;
    void ServiceInPlaceWaits() override;
    void StopInPlaceWaits() override;
    void OnGuestSynchronization() override;
    void InvalidateGPUCache() override;
    void UnmapMemory(DAddr addr, uint64_t size) override;
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size, bool preserve_contents = false) override;
    void SignalFence(std::function<void()>&& func) override;
    void SignalMemoryOperationFence(std::function<void()>&& func) override;
    void WaitForFence() override;
    void SyncOperation(std::function<void()>&& func) override;
    void SignalFenceAtListEnd(std::function<void()>&& func) override;
    void SignalSyncPoint(uint32_t value) override;
    void SignalSyncPointPassedAtDecode(uint32_t value) override;
    void SignalReference() override;
    void ReleaseFences(bool force = true) override;
    void ReleaseDrawLocks() override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;
    void TickFrame() override;
    bool AccelerateConditionalRendering() override;
    bool TryFlushQueryResults(DAddr addr, uint64_t size) override;
    bool AccelerateSurfaceCopy(const VideoCommon::IR::BlitSurface& src,
                               const VideoCommon::IR::BlitSurface& dst,
                               const VideoCommon::IR::BlitConfig& copy_config) override;
    VideoCore::AccelerateDMAInterface& AccessAccelerateDMA() override;
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const uint8_t> memory) override;
    void LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback, std::string_view content_identity = {}, std::string_view game_path = {}, std::string_view game_context = {}, VideoCore::ShaderImportRequest* import = nullptr) override;

    void InitializeChannel(Tegra::Control::ChannelState& channel) override;

    void BindChannel(Tegra::Control::ChannelState& channel) override;

    void ReleaseChannel(int32_t channel_id) override;

    std::optional<FramebufferTextureInfo> AccelerateDisplay(const Tegra::FramebufferConfig& config,
                                                            DAddr framebuffer_addr,
                                                            uint32_t pixel_stride);

private:
    static constexpr size_t MAX_TEXTURES = 192;
    static constexpr size_t MAX_IMAGES = 48;
    static constexpr size_t MAX_IMAGE_VIEWS = MAX_TEXTURES + MAX_IMAGES;

    static constexpr VkDeviceSize DEFAULT_BUFFER_SIZE = 4 * sizeof(float);

    /// Where the arguments of a draw are: in its blocks or in a buffer the GPU reads
    enum class DrawArguments { Direct, Indirect };

    /// For the draw of ir_draw
    template <typename Func>
    void PrepareDraw(DrawArguments arguments, Func&&);

    void InvalidateInner(std::span<const std::pair<DAddr, std::size_t>> sequences,
                         bool const_buffer_uploads);
    [[nodiscard]] bool OthersWaitForDrawLocks() const noexcept;

    void DrawVtgAsCompute(const GraphicsPipeline* pipeline);

    void FlushWork(const VideoCommon::IR::DrawBlocks* draw);

    /// Before anything that reads or clears the dirty flags: the changes of the blocks
    /// set them instead of the register writes
    void TakeBlockChanges();

    /// The current channel takes its state from these blocks, null without a channel
    void SetDrawBlocks(const VideoCommon::IR::DrawBlocks* blocks);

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
    /// Units of the depth bias on a device without 24 bit depth buffers
    [[nodiscard]] float ScaleD24DepthBias(float units) const;
    void HandleTransformFeedback(const VideoCommon::IR::DrawBlocks& blocks);

    /// Host format of each guest vertex attribute type and size, VK_FORMAT_UNDEFINED until first used
    std::array<VkFormat, 512> vertex_format_cache{};

    Tegra::GPU& gpu;
    Tegra::MaxwellDeviceMemoryManager& device_memory;

    const Device& device;
    const bool has_dynamic_vertex_input;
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
    OotNetwork oot_network{*this};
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
    uint32_t frame_draws = 0;
    uint32_t frame_skipped_draws = 0;
    float depth_compare_offset = 0.0f;
    /// State of the current channel and arguments of its last draw, null without a channel
    const VideoCommon::IR::DrawBlocks* ir_draw{};
};

} // namespace Vulkan
