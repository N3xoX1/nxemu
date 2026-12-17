// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>

#include <boost/container/static_vector.hpp>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/engines/maxwell_dma.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/rasterizer_interface.h"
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

namespace Engines {
class Maxwell3D;
}

} // namespace Tegra

namespace VideoCommon::IR {
struct DepthStencilBlock;
struct DrawBlocks;
struct VertexBuffersBlock;
struct VertexInputBlock;
struct ViewportsBlock;
}

namespace Vulkan {

struct FramebufferTextureInfo;

class Device;
class StateTracker;

/// Host viewport of a guest viewport, with its coordinates multiplied by scale
[[nodiscard]] VkViewport GetViewportState(const Device& device,
                                          const Tegra::Engines::Maxwell3D::Regs& regs,
                                          size_t index, float scale, float depth_offset);
[[nodiscard]] VkViewport GetViewportState(const Device& device,
                                          const VideoCommon::IR::ViewportsBlock& block,
                                          size_t index, float scale, float depth_offset);

class AccelerateDMA : public Tegra::Engines::AccelerateDMAInterface {
public:
    explicit AccelerateDMA(BufferCache& buffer_cache, TextureCache& texture_cache,
                           Scheduler& scheduler);

    bool BufferCopy(GPUVAddr start_address, GPUVAddr end_address, u64 amount) override;

    bool BufferClear(GPUVAddr src_address, u64 amount, u32 value) override;

    bool ImageToBuffer(const Tegra::DMA::ImageCopy& copy_info, const Tegra::DMA::ImageOperand& src,
                       const Tegra::DMA::BufferOperand& dst) override;

    bool BufferToImage(const Tegra::DMA::ImageCopy& copy_info, const Tegra::DMA::BufferOperand& src,
                       const Tegra::DMA::ImageOperand& dst) override;

    bool ImageToImage(Tegra::MemoryManager& gpu_memory, const Tegra::DMA::ImageCopy& copy_info,
                      const Tegra::DMA::ImageOperand& src,
                      const Tegra::DMA::ImageOperand& dst) override;

private:
    template <bool IS_IMAGE_UPLOAD>
    bool DmaBufferImageCopy(const Tegra::DMA::ImageCopy& copy_info,
                            const Tegra::DMA::BufferOperand& src,
                            const Tegra::DMA::ImageOperand& dst);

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
        u32 total;
        u32 skipped; ///< Skipped while their pipeline compiles
        bool new_render_targets; ///< Some image was drawn to for the first time
    };
    /// Returns the draws since the previous call
    FrameDraws TakeFrameDraws();

    void Draw(bool is_indexed, u32 instance_count) override;
    bool DrawIndirect() override;
    bool SupportsNativeIndexedIndirect() const override;
    void DrawTexture() override;
    void Clear(u32 layer_count) override;
    void DispatchCompute() override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(GPUVAddr gpu_addr, VideoCommon::QueryType type,
               VideoCommon::QueryPropertiesFlags flags, u32 payload, u32 subreport) override;
    void BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr, u32 size) override;
    void DisableGraphicsUniformBuffer(size_t stage, u32 index) override;
    bool PrefetchUniform(size_t stage, u32 index, DAddr device_addr, u32 max_size,
                         VideoCommon::UniformPrefetch& prefetch) override;
    u64 UniformPrefetchPosition() override;
    void ApplyUniformPrefetch(size_t stage, u32 index,
                              const VideoCommon::UniformPrefetch& prefetch) override;
    void ResetUniformPrefetch(u64 position) override;
    void FlushAll() override;
    void FlushRegion(DAddr addr, u64 size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void FlushNativeRegion(DAddr addr, u64 size) override;
    bool MayFlushSharedPage(DAddr addr, u64 size) override;
    bool MayHaveComputeWrites(DAddr addr, u64 size) override;
    u64 ComputeWriteEpoch() override;
    VideoCore::SharedPageAccess ObserveSharedPage(DAddr addr, u64 size) override;
    bool AwaitsProtectedDownload(DAddr addr, u64 size) override;
    bool AwaitsProtectedBufferDownload(DAddr addr, u64 size) override;
    bool HasReadCachedProtectedDownloads() const override;
    void WaitProtectedBufferDownloads(DAddr addr, u64 size) override;
    bool CommitReadbacksForEarlySignal() override;
    bool HasPendingResult(DAddr addr, u64 size) override;
    void GpuWrittenResults(DAddr addr, u64 size,
                           std::vector<std::pair<DAddr, u64>>& ranges) override;
    void FlushRegionImpl(DAddr addr, u64 size, VideoCommon::CacheType which, bool native_read);
    bool MustFlushRegion(DAddr addr, u64 size,
                         VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override;
    void InvalidateRegion(DAddr addr, u64 size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void InnerConstBufferInvalidation(
        std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void OnCacheInvalidation(DAddr addr, u64 size) override;
    void OnCoarseCacheInvalidation(DAddr addr, u64 size) override;
    u64 OnCacheInvalidationAhead(DAddr addr, u64 size) override;
    bool OnCPUWrite(DAddr addr, u64 size) override;
    bool IsCachedOnlyForQueryResults(DAddr addr, u64 size) const override;
    bool IsReadCachedOnlyForQueryResults(DAddr addr, u64 size) const override;
    void WaitInPlaceReads(DAddr addr, u64 size) override;
    void ServiceInPlaceWaits() override;
    void StopInPlaceWaits() override;
    void OnGuestSynchronization() override;
    void InvalidateGPUCache() override;
    void UnmapMemory(DAddr addr, u64 size) override;
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size, bool preserve_contents = false) override;
    void SignalFence(std::function<void()>&& func) override;
    void SignalMemoryOperationFence(std::function<void()>&& func) override;
    void WaitForFence() override;
    void SyncOperation(std::function<void()>&& func) override;
    void SignalSyncPoint(u32 value) override;
    void SignalSyncPointPassedAtDecode(u32 value) override;
    void SignalReference() override;
    void ReleaseFences(bool force = true) override;
    void ReleaseDrawLocks() override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    bool TakesIrBlocks() const override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;
    void TickFrame() override;
    bool AccelerateConditionalRendering() override;
    bool TryFlushQueryResults(DAddr addr, u64 size) override;
    bool AccelerateSurfaceCopy(const Tegra::Engines::Fermi2D::Surface& src,
                               const Tegra::Engines::Fermi2D::Surface& dst,
                               const Tegra::Engines::Fermi2D::Config& copy_config) override;
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override;
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const u8> memory) override;
    void LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback, std::string_view content_identity = {}, std::string_view game_path = {}, std::string_view game_context = {}, VideoCore::ShaderImportRequest* import = nullptr) override;

    void InitializeChannel(Tegra::Control::ChannelState& channel) override;

    void BindChannel(Tegra::Control::ChannelState& channel) override;

    void ReleaseChannel(s32 channel_id) override;

    std::optional<FramebufferTextureInfo> AccelerateDisplay(const Tegra::FramebufferConfig& config,
                                                            VAddr framebuffer_addr,
                                                            u32 pixel_stride);

private:
    static constexpr size_t MAX_TEXTURES = 192;
    static constexpr size_t MAX_IMAGES = 48;
    static constexpr size_t MAX_IMAGE_VIEWS = MAX_TEXTURES + MAX_IMAGES;

    static constexpr VkDeviceSize DEFAULT_BUFFER_SIZE = 4 * sizeof(float);

    enum class DrawArguments { Registers, Indirect };

    template <typename Func>
    void PrepareDraw(bool is_indexed, DrawArguments arguments, Func&&);

    /// What the bindings of a draw were resolved from
    struct DrawBindings {
        const GraphicsPipeline* pipeline{};
        const Tegra::Engines::Maxwell3D* maxwell3d{};
        u64 state_generation{};
        u64 record_epoch{};
        u64 descriptor_epoch{};
        u64 deleted_buffers_epoch{};
        u64 gpu_write_epoch{};
        u64 memory_epoch{};
        Maxwell::PrimitiveTopology topology{};
        bool is_indexed{};

        bool operator==(const DrawBindings&) const = default;
    };

    [[nodiscard]] DrawBindings CurrentDrawBindings(const GraphicsPipeline* pipeline,
                                                   bool is_indexed) const;
    [[nodiscard]] bool CanKeepBindingsOf(const GraphicsPipeline* pipeline) const;
    [[nodiscard]] bool ConfigureFromLastDraw(GraphicsPipeline* pipeline, bool is_indexed);
    void InvalidateInner(std::span<const std::pair<DAddr, std::size_t>> sequences,
                         bool const_buffer_uploads);
    [[nodiscard]] bool OthersWaitForDrawLocks() const noexcept;
    /// After the caches take a change, so a draw that sees the new epoch sees the change
    void ChangeMemoryEpoch();

    void DrawVtgAsCompute(const GraphicsPipeline* pipeline);

    void FlushWork();

    void UpdateDynamicStates();

    /// Before anything that reads or clears the dirty flags: the changes of the blocks
    /// set them instead of the register writes
    void TakeBlockChanges();

    /// The state comes from these blocks until the next call, or from the registers when null.
    /// Everything that uses the state calls it first.
    void SetDrawBlocks(const VideoCommon::IR::DrawBlocks* blocks);

    // The same state from the blocks of a direct draw (vk_draw_state.cpp)
    void UpdateDynamicStates(const VideoCommon::IR::DrawBlocks& blocks);
    void UpdateViewportsState(const VideoCommon::IR::DrawBlocks& blocks);
    void UpdateScissorsState(const VideoCommon::IR::ViewportsBlock& block);
    void UpdateDepthBiasEnable(const VideoCommon::IR::RasterBlock& raster,
                               VideoCommon::IR::Topology topology);
    void UpdateStencilFaces(const VideoCommon::IR::DepthStencilBlock& block);
    void UpdateStateEnables(const VideoCommon::IR::DrawBlocks& blocks);
    void UpdateBlending(const VideoCommon::IR::DrawBlocks& blocks);
    void RefreshVertexInput(const VideoCommon::IR::VertexInputBlock& input,
                            const VideoCommon::IR::VertexBuffersBlock& buffers);
    /// Compares the blocks with the registers, with NXEMU_GPU_IR=verify
    void VerifyBlocks(const VideoCommon::IR::DrawBlocks& blocks) const;
    /// Viewport depths include the offset: a new one means new viewports
    void SetDepthCompareOffset(float offset);
    /// Units of the depth bias on a device without 24 bit depth buffers
    [[nodiscard]] float ScaleD24DepthBias(float units) const;
    void ClearVertexInputFlags();

    void HandleTransformFeedback();

    void UpdateViewportsState(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateScissorsState(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthBias(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateBlendConstants(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthBounds(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateStencilFaces(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateLineWidth(Tegra::Engines::Maxwell3D::Regs& regs);

    void UpdateCullMode(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthBoundsTestEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthTestEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthWriteEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthCompareOp(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdatePrimitiveRestartEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateRasterizerDiscardEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthBiasEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateLogicOpEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateDepthClampEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateFrontFace(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateStencilOp(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateStencilTestEnable(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateLogicOp(Tegra::Engines::Maxwell3D::Regs& regs);
    void UpdateBlending(Tegra::Engines::Maxwell3D::Regs& regs);

    void UpdateVertexInput(Tegra::Engines::Maxwell3D::Regs& regs);
    void RefreshVertexInput(Tegra::Engines::Maxwell3D::Regs& regs);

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
    u32 vtg_instance_count{};
    /// The next draw running its stages as compute reads its arguments from GPU memory
    bool vtg_indirect{};
    u32 vtg_indirect_instance_mask{};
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

    boost::container::static_vector<u32, MAX_IMAGE_VIEWS> image_view_indices;
    std::array<VideoCommon::ImageViewId, MAX_IMAGE_VIEWS> image_view_ids;
    boost::container::static_vector<VkSampler, MAX_TEXTURES> sampler_handles;

    DrawBindings last_draw_bindings{};
    u64 last_draw_buffer_generation{};
    /// Only between draws: a draw owns the locks it runs under
    bool draw_locks_kept{};
    u32 draws_under_locks{};
    static constexpr u32 MAX_DRAWS_UNDER_LOCKS = 64;
    /// Unchanged by the constant buffer uploads that Maxwell3D::BufferChanges records
    std::atomic<u64> memory_epoch{};

    void WaitInPlaceTick(u64 tick);
    /// Has the GPU thread submit `tick`, false when it stopped
    bool RequestInPlaceSubmit(u64 tick);

    std::mutex in_place_wait_mutex;
    std::condition_variable in_place_wait_cv;
    u64 in_place_submit_tick{};
    bool in_place_waits_stopped{};
    std::atomic<bool> in_place_submit_requested{};

    /// Records the barrier of a guest wait for idle.
    void IdleBarrier();
    /// Records the barrier a guest wait for idle left to the next shader storage writes.
    void OrderStorageWrites();

    VkPipelineStageFlags image_write_stages{};
    /// Graphics shaders wrote to buffers or images since the last idle barrier
    bool has_storage_writes{};
    /// The guest waited for idle and shader storage writes must not pass earlier reads
    bool owes_idle_barrier{};
    u32 draw_counter = 0;
    /// Render target formats the integer target mask below was taken from (8 bits each)
    u64 last_target_formats = 0;
    /// Render targets whose format is integer: blending is recorded off for them
    u32 last_integer_targets = 0;
    u32 frame_draws = 0;
    u32 frame_skipped_draws = 0;
    float depth_compare_offset = 0.0f;
    /// Blocks of the direct draw being recorded
    const VideoCommon::IR::DrawBlocks* ir_draw{};
};

} // namespace Vulkan
