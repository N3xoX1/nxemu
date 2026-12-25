// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/ir/compute_batch_tracker.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/pointer_windows.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/renderer_metal/mtl_argument_buffer.h"
#include "yuzu_video_core/renderer_metal/mtl_blit_image.h"
#include "yuzu_video_core/renderer_metal/mtl_buffer_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_fence_manager.h"
#include "yuzu_video_core/renderer_metal/mtl_pipeline_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_render_pass_state.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_transform_feedback.h"
#include "yuzu_video_core/renderer_vulkan/descriptor_lookup.h"

namespace Core {
class System;
}

namespace Metal {
class Device;
class RescalingMaskBuilder;
class Scheduler;

// Whether captured transform feedback is written back to guest RAM. Not dead
// code: Legends Z-A's character creator captures a mesh, fences and reads the
// vertices back on the CPU, so having this off is a known correctness
// compromise. Off anyway - the guest only sees the write if the drain waits for
// the capture first, and that wait costs 1758 flushes a second, GPU occupancy
// 88% -> 42%, Legends Z-A 21 -> 17 fps. Waiting on the capture's own tick
// instead of Finish()ing changes nothing, it is still in the unsubmitted chunk.
// Re-enable once captures can be published without a pipeline stall.
constexpr bool XFB_WRITEBACK_ENABLED = false;

class AccelerateDMA final : public VideoCore::AccelerateDMAInterface {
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

private:
    /// Don't just return false here. The engine's fallback goes through guest
    /// memory, and a render target the GPU never wrote back reads as nothing.
    template <bool IS_IMAGE_UPLOAD>
    bool DmaBufferImageCopy(const VideoCommon::IR::ImageCopy& copy_info,
                            const VideoCommon::IR::BufferOperand& buffer_operand,
                            const VideoCommon::IR::ImageOperand& image_operand);

    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    Scheduler& scheduler;
};

/// Metal rasterizer. A draw whose pipeline fails to build is skipped rather
/// than issued with wrong state.
class RasterizerMetal final : public VideoCore::RasterizerInterface,
                              protected VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
public:
    explicit RasterizerMetal(Tegra::GPU& gpu, Tegra::MaxwellDeviceMemoryManager& device_memory,
                             const Device& device, MemoryAllocator& memory_allocator,
                             StagingBufferPool& staging_pool, Scheduler& scheduler);
    ~RasterizerMetal() override;

    void Draw(bool is_indexed, u32 instance_count) override;
    bool DrawIndirect() override;
    void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) override;
    void Clear(const VideoCommon::IR::ClearCommand&) override;
    void DispatchCompute(const VideoCommon::IR::ComputeCommand& command) override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(const VideoCommon::IR::QueryCommand&) override;
    void BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr, u32 size) override;
    void DisableGraphicsUniformBuffer(size_t stage, u32 index) override;
    bool PrefetchUniform(size_t stage, u32 index, DAddr device_addr, u32 max_size,
                         VideoCommon::UniformPrefetch& prefetch) override;
    u64 UniformPrefetchPosition() override;
    void ApplyUniformPrefetch(size_t stage, u32 index,
                              const VideoCommon::UniformPrefetch& prefetch) override;
    void ResetUniformPrefetch(u64 position) override;
    void FlushAll() override;
    void FlushNativeRegion(DAddr addr, u64 size) override;
    bool MayFlushSharedPage(DAddr addr, u64 size) override;
    bool MayHaveComputeWrites(DAddr addr, u64 size) override;
    u64 ComputeWriteEpoch() override;
    VideoCore::SharedPageAccess ObserveSharedPage(DAddr addr, u64 size) override;
    bool AwaitsProtectedDownload(DAddr addr, u64 size) override;
    bool AwaitsProtectedBufferDownload(DAddr addr, u64 size) override;
    bool HasReadCachedProtectedDownloads() const override;
    void WaitProtectedBufferDownloads(DAddr addr, u64 size) override;
    bool HasPendingResult(DAddr addr, u64 size) override;
    bool CommitReadbacksForEarlySignal() override;
    void DiscardReadbacksForEarlySignal(DAddr addr, u64 size) override;
    void FlushRegion(DAddr addr, u64 size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    bool MustFlushRegion(DAddr addr, u64 size,
                         VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void InvalidateRegion(DAddr addr, u64 size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) override;
    void InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void InnerConstBufferInvalidation(
        std::span<const std::pair<DAddr, std::size_t>> sequences) override;
    void OnCacheInvalidation(PAddr addr, u64 size) override;
    u64 OnCacheInvalidationAhead(PAddr addr, u64 size) override;
    void OnCoarseCacheInvalidation(PAddr addr, u64 size) override;
    bool OnCPUWrite(PAddr addr, u64 size) override;
    void OnGuestSynchronization() override;
    bool IsReadCachedOnlyForQueryResults(DAddr addr, u64 size) const override;
    RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override;
    void InvalidateGPUCache() override;
    void UnmapMemory(DAddr addr, u64 size) override;
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size,
                         bool preserve_contents = false) override;
    void SignalFence(std::function<void()>&& func) override;
    void SignalMemoryOperationFence(std::function<void()>&& func) override;
    void WaitForFence() override;
    void SyncOperation(std::function<void()>&& func) override;
    void SignalSyncPoint(u32 value) override;
    void SignalSyncPointPassedAtDecode(u32 value) override;
    void SignalReference() override;
    void ReleaseFences(bool force) override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;
    void TickFrame() override;

    bool AccelerateConditionalRendering() override;
    bool HasDrawTransformFeedback() override;
    bool AccelerateSurfaceCopy(const VideoCommon::IR::BlitSurface& src,
                               const VideoCommon::IR::BlitSurface& dst,
                               const VideoCommon::IR::BlitConfig& copy_config) override;
    VideoCore::AccelerateDMAInterface& AccessAccelerateDMA() override;
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const u8> memory) override;
    void LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback,
                           std::string_view content_identity = {}, std::string_view game_path = {},
                           std::string_view game_context = {},
                           VideoCore::ShaderImportRequest* import = nullptr) override;
    void InitializeChannel(Tegra::Control::ChannelState& channel) override;
    void BindChannel(Tegra::Control::ChannelState& channel) override;
    void ReleaseChannel(s32 channel_id) override;

    /// Hands recorded work to the worker and commits mid-frame. Without this a
    /// guest thread waiting on a fence waits out the whole frame's command list.
    void FlushWork();

    /// Null when @p config has not been rendered yet. Optionally reports the
    /// view's UNSCALED guest extent, what a guest-space crop is normalised to.
    [[nodiscard]] MTL::Texture* GetFramebufferTexture(const Tegra::FramebufferConfig& config,
                                                      u32* unscaled_width = nullptr,
                                                      u32* unscaled_height = nullptr);

    struct FrameDraws {
        u32 total{};
        u32 skipped{};
        bool new_render_targets{};
    };
    [[nodiscard]] FrameDraws TakeFrameDraws();

private:
    /// Occlusion counts. Metal has no query pool: a pass names one visibility buffer and each
    /// draw accumulates into the 8-byte slot its encoder's visibility mode picks, overwritten
    /// (not accumulated) across passes. Every counting range (a pass between two resets or
    /// queries) gets its own slot from a ring, and a query sums its ranges once the GPU is done.
    /// Once a title has counted, every pass names the buffer, so toggling counting no longer
    /// ends the pass.
    void EnsureVisibilityBuffer();
    void BeginPassVisibility(RenderPassState& pass);
    /// The slot this draw counts into, a new one when the pass or the counter range changed.
    [[nodiscard]] u32 CountingSlot();
    /// Publishes the queries whose submissions completed; with wait, all of them.
    void ResolveOcclusionQueries(bool wait);
    /// Publishes the pending answers that overlap [gpu_addr, gpu_addr + size), waiting for them.
    void ResolveOcclusionQueriesAt(GPUVAddr gpu_addr, u64 size);
    /// Invalidates pending occlusion queries overlapping a CPU write / invalidation / unmap.
    void InvalidatePendingOcclusion(DAddr addr, u64 size);
    void InvalidateSequences(std::span<const std::pair<DAddr, std::size_t>> sequences,
                             bool const_buffer_uploads);

    struct PendingOcclusion {
        u64 tick;
        u64 first_slot;
        u64 end_slot;
        GPUVAddr gpu_addr;
        Tegra::MemoryManager* memory;
        bool has_timeout;
        DAddr device_addr = 0;
        /// Its pages are kept unreadable by the guest CPU until the result is written.
        bool protected_result = false;
        /// True when guest CPU/DMA/newer query overwrote this address before retirement.
        bool invalidated = false;
        VideoCommon::Coherence::PhysicalDependencyTracker::Publication pending;
        u64 mapping_gen = 0;
        u64 gpu_mapping_gen = 0;
    };
    void RecordPublishedQuery(Tegra::MemoryManager& memory, GPUVAddr addr, bool timeout,
                              u64 tick, u64 mapping_gen, u64 gpu_mapping_gen);
    void ProtectResult(DAddr addr, u64 size, s32 delta);
    /// Latest submission tick of a pending occlusion result overlapping the range, or 0.
    u64 PendingOcclusionTickAt(DAddr addr, u64 size);
    /// Counts of protected query result pages (lock-free bitmap lives in m_coherence_manager).
    std::unordered_map<u64, u32> m_protected_result_counts;
    std::mutex m_protected_result_mutex;
    static constexpr u32 VISIBILITY_SLOTS = 16384;
    static constexpr u32 NO_VISIBILITY_SLOT = ~0u;
    Owned<MTL::Buffer> m_visibility_buffer;
    std::vector<u64> m_visibility_slot_tick;
    std::deque<PendingOcclusion> m_pending_occlusion;
    std::atomic<u32> m_pending_occlusion_count{0};
    std::atomic<u64> m_last_occlusion_tick{0};
    std::atomic<bool> m_occlusion_needs_fence{false};
    std::mutex m_occlusion_mutex;
    std::mutex m_occlusion_resolve_mutex;
    u64 m_visibility_next{};         ///< Monotonic, the ring slot is this modulo VISIBILITY_SLOTS.
    u64 m_visibility_first{};        ///< First slot of the current counter range.
    u64 m_visibility_current{~0ull}; ///< Slot draws count into now, ~0 when none.
    u64 m_visibility_current_pass{};
    u32 m_visibility_pass_slot{NO_VISIBILITY_SLOT};
    bool m_occlusion_used{};
    bool m_zpass_enabled{};

    /// Active GPU-evaluated conditional rendering predicate (avoids synchronous
    /// m_scheduler.Wait() on ProcessQueryCondition while occlusion results are
    /// still in flight on the GPU).
    struct GpuPredicate {
        bool active{false};
        bool cpu_resolved{false};
        bool cpu_result{true};
        const void* engine{};
        VideoCommon::IR::Predicate::Mode mode{};
        GPUVAddr condition_addr{};
        bool from_buffer{false};
        DAddr predicate_cpu_addr{};
        u32 predicate_bytes{};
        bool a_from_gpu{false};
        bool a_is_64bit{true};
        u64 a_first_slot{};
        u64 a_end_slot{};
        u64 a_cpu_value{};
        bool b_from_gpu{false};
        bool b_is_64bit{true};
        u64 b_first_slot{};
        u64 b_end_slot{};
        u64 b_cpu_value{};
        u64 wait_tick{};
    };
    GpuPredicate m_gpu_predicate{};
    [[nodiscard]] bool EvaluateGpuPredicateOnCpu();
    [[nodiscard]] bool ResolveBufferPredicate(MTL::Buffer*& out_buffer, u32& out_offset);
    /// The arguments of a draw that the GPU turns into nothing when the predicate fails. Not
    /// valid when the GPU cannot tell.
    [[nodiscard]] PatchedIndirect MakePredicatedDraw(const DrawParams& params);

    /// Distinct from m_draw_counter: resetting that one here would make
    /// FlushCommands drop a buffer that does have work in it.
    u32 m_flush_work_counter{};
    u32 m_dispatch_checks{};
    /// Work units per submission, halved whenever the GPU watchdog kills one.
    u32 m_work_to_commit{512};
    u32 m_seen_timeouts{};
    /// Wall-clock time and GPU tick of the last watchdog kill or bound growth.
    /// Growing back requires both real elapsed time without a kill and completed
    /// GPU submissions, so draw-heavy titles settle instead of bouncing back in
    /// milliseconds.
    std::chrono::steady_clock::time_point m_last_watchdog_event{};
    u64 m_watchdog_gpu_tick{};
    static constexpr std::chrono::seconds WATCHDOG_GROW_COOLDOWN{10};
    static constexpr u64 WATCHDOG_GROW_MIN_GPU_TICKS = 64;
    /// Encoded GPU work beyond the draws themselves (capture kernels, index
    /// expansions, gathers), so the cadence follows the command buffer.
    u32 m_recorded_gpu_work{};
    /// Submission the FlushWork counters belong to.
    u64 m_flush_work_tick{};

    /// Clearing more than the guest asked for destroys contents it expected to keep.
    struct ClearAspects {
        bool color{};
        bool depth{};
        bool stencil{};
        u32 color_target{};
        /// A clear is a load action, which would cover every layer of the pass.
        u32 layer{};
        u32 layer_count{1};
        /// A load action has no channel mask, so a partial clear must be drawn.
        u32 color_mask{0xf};
        /// The guest's stencil write mask, for the same reason.
        u32 stencil_mask{0xff};
        /// Non-null when the clear is predicated on the GPU via conditional indirect args.
        MTL::Buffer* indirect_buffer{};
        u32 indirect_offset{};
    };

    struct IndirectDraw {
        MTL::Buffer* buffer{};
        u32 offset{};
        u32 stride{};
        /// Entry count resolved on the GPU. See IndexPass::PatchIndirectCount.
        bool include_count{};
        /// The "indirect buffer" is a transform-feedback BYTE count, not draw
        /// arguments. See IndexPass::MakeByteCountDrawArgs.
        bool is_byte_count{};
        u32 count{};
        u32 instance_mask{0xFFFFFFFFu};
    };

    /// @p indirect is null for an ordinary draw.
    void DrawImpl(bool is_indexed, u32 instance_count, const IndirectDraw* indirect);

    /// False when there is nothing to draw into.
    bool UpdateRenderTargets(bool is_clear, const ClearAspects& aspects,
                             const VideoCommon::IR::ClearCommand* clear = nullptr);
    void FlushRegionImpl(DAddr addr, u64 size, VideoCommon::CacheType which, bool native_read);
    /// Points aliased colour slots that `written` leaves alone at throwaway
    /// memoryless targets, so only the slot that writes stores to the image.
    void ScratchUnwrittenAliases(RenderPassState& pass, u32 written);

    void UpdatePipelineState();
    [[nodiscard]] PipelineAttachments CurrentPipelineAttachments();

    /// Where the state of the draws is, in the bound channel
    void SetDrawBlocks(const VideoCommon::IR::DrawBlocks* blocks);

    /// Sets the dirty flags of what changed in the blocks since the last call
    void TakeBlockChanges();

    /// What UpdatePipelineState reads besides the state its dirty flag covers.
    struct PipelineStateInputs {
        const void* engine{};
        const void* framebuffer{};
        u64 rt_dirty_generation{}; ///< a new framebuffer can take the address of a freed one
        VideoCommon::IR::Topology topology{};
        bool has_geometry_stage{};

        [[nodiscard]] bool operator==(const PipelineStateInputs&) const noexcept = default;
    };

    struct StageResources {
        StagingBufferRef argument_buffer{};
        StagingBufferRef table_argument_buffer{};
        /// The draw must be dropped: the encoder still holds the previous
        /// draw's buffer, so rendering anyway samples another object's data.
        bool resources_failed{};
        /// Fragment stage: the shader reads color attachments through framebuffer
        /// fetch and wants its push constant block, with this selector, bound.
        bool reads_attachments{};
        u32 attachment_reads{~0U};
        /// Resolution scaling push constants (matches RescalingLayout word layout:
        /// 4 texture mask words + 2 image mask words).
        bool uses_rescaling{};
        std::array<u32, 6> rescaling_masks{};
        /// Vertex stage: true when at least one bound texture/image was written by
        /// the GPU (so a StageFragment -> StageVertex barrier is needed).
        bool reads_gpu_texture{};
    };

    /// A pixel local read of the fragment stage, and which of the views it samples
    struct AttachmentRead {
        size_t view;
        Shader::PixelLocalRead kind;
    };

    /// Picks the color attachment each pixel local read of the fragment shader takes
    /// through framebuffer fetch, and nulls the view it would have sampled instead.
    u32 SelectAttachmentReads(const CompactStageInfo& fragment,
                              std::span<const AttachmentRead> reads,
                              std::span<VideoCommon::ImageViewInOut> views, u32 scratch);

    /// The colour attachments a draw with `pipeline` may modify.
    [[nodiscard]] u32 WrittenColorAttachments(const GraphicsPipeline& pipeline) const;

    /// The aliased colour slots a draw writing `written` renders into scratch.
    [[nodiscard]] u32 AliasScratch(u32 num_color, u32 written) const;

    struct VtgStageBindings {
        bool is_indexed{};
        bool is_indirect{};
        u32 indirect_instance_mask{0xFFFFFFFFu};
        u32 vertex_count{};
        u32 instance_count{};
        u32 base_vertex{};
        u32 first_index{};
        u32 base_instance{};
        u32 index_bytes{};

        bool runs{};
        u32 vertex_invocations{};
        u32 geometry_invocations{};
        u32 output_vertices{};
        u32 output_indices{};
        u32 total_primitives{};
        u32 indirect_capacity{};
        StagingBufferRef info_buffer;
        StagingBufferRef vertex_out;
        StagingBufferRef geometry_out;
        StagingBufferRef index_out;
        MTL::Buffer* indirect_args_buffer{};
        u32 indirect_args_offset{};
        u64 index_size{};
        bool emits_points{};
        StagingBufferRef passthrough_arg_buffer;
    };

    struct VtgDispatch {
        StagingBufferRef vertex_arg_buffer;
        MTL::Buffer* index_buffer{};
        u64 index_gpu_address{};
        u32 index_offset{};
        u32 index_count{};
        MTL::Buffer* indirect_draw_buffer{};
        u32 indirect_draw_offset{};
    };

    /// Addresses the kernels of an emulated geometry stage take after the guest's buffers
    struct VtgArguments {
        boost::container::small_vector<u64, 3 + Shader::VtgDrawInfo::NUM_ATTRIBUTES> vertex;
        std::array<u64, 4> geometry{};
    };

    /// Push constants of the graphics stages
    struct DrawPushConstants {
        u32 attachment_reads{};
        u32 down_factor_bits{0x3F800000u};
        std::array<f32, 4> render_area{};
        std::array<u32, 6> rescaling_masks{};
        bool has_pointer_windows{}; ///< the windows themselves are large, and rare

        [[nodiscard]] bool operator==(const DrawPushConstants&) const noexcept = default;
    };

    /// A draw on its way through the stages of DrawImpl, in the order they fill it
    struct DrawContext {
        bool is_indexed{}; ///< as the guest draws it
        u32 instance_count{};
        const IndirectDraw* guest_indirect{}; ///< null for an ordinary draw

        // SelectDrawPipeline
        GraphicsPipeline* pipeline{};
        /// Non-null when the guest's geometry stage is emulated: the vertex program
        /// runs as a compute kernel, a second expands its output into primitives, and
        /// the render pipeline's vertex function is a generated passthrough.
        const GeometryEmulation* geometry{};
        const VtgEmulation* vtg{};
        const GeometryEmulation* xfb_capture{}; ///< only captures, the draw is an ordinary one
        bool vtg_xfb{};
        bool vtg_gpu_indirect{};
        bool discard_with_vertex_writes{}; ///< rasterizes nothing, but its vertex stage writes

        // TestDrawPredicate
        bool use_gpu_predicate{};

        // BindDrawResources, then ResolveDrawIndices and ResolveVertexStreams
        DrawParams params{}; ///< as Metal draws it
        VtgStageBindings vtg_bindings{};
        std::array<StageResources, NUM_PIPELINE_STAGES> stages{};
        IndexBufferBinding index_binding{};
        std::span<const BufferBinding> vertex_bindings{};
        u32 enabled_vertex_slots{};
        u32 vertex_stream_mask{};
        boost::container::small_vector<u64, 4> vertex_stream_addrs;

        // ResolveDrawState
        VideoCommon::IR::Topology topology{}; ///< what the rasterizer gets
        MTL::PrimitiveType primitive{MTL::PrimitiveTypeTriangle};
        RasterState raster{};
        DepthStencilState depth_stencil_state{}; ///< as the guest set it
        MTL::DepthStencilState* depth_stencil{};
        MTL::Texture* d24_equal_depth_tex{}; ///< the shader does the depth test against it

        // RecordDrawCaptures, then ResolveIndirectDraw and ResolveDrawPredicate
        VtgDispatch vtg_dispatch{};
        IndirectDraw indirect{}; ///< no buffer when the CPU knows the arguments

        // OpenDrawPass
        u32 written_attachments{};
        u32 visibility_slot{};

        // What the worker does not have yet
        bool viewports_changed{};
        bool dynamic_changed{};
        bool push_changed{};
        bool vertex_push{}; ///< does the stage read the push constants
        bool fragment_push{};
    };

    /// Writes one argument buffer PER STAGE - never one shared: SPIRV-Cross
    /// numbers `[[id(N)]]` from zero independently for each stage.
    void ConfigureGraphicsResources(GraphicsPipeline& pipeline, bool is_indexed,
                                    std::array<StageResources, NUM_PIPELINE_STAGES>& out,
                                    bool descriptors_synced = false,
                                    VtgStageBindings* vtg_bindings = nullptr,
                                    GraphicsPipeline** out_pipeline = nullptr);

    // The stages of DrawImpl, in order. Those that return a bool drop the draw when it is false.

    /// Resolves the render targets and the pipeline state
    [[nodiscard]] bool PrepareDrawTargets();
    [[nodiscard]] bool SelectDrawPipeline(DrawContext& draw);
    /// Conditional rendering: false when the CPU already knows the draw is off
    [[nodiscard]] bool TestDrawPredicate(DrawContext& draw);
    /// Returns the submission the bindings are made for
    [[nodiscard]] u64 BeginDrawBindings(const DrawContext& draw);
    [[nodiscard]] bool BindDrawResources(DrawContext& draw);
    [[nodiscard]] bool ResolveDrawIndices(DrawContext& draw);
    void ResolveVertexStreams(DrawContext& draw);
    /// Raster, depth and stencil state
    void ResolveDrawState(DrawContext& draw);
    /// Transform feedback, and the geometry stage when it is emulated
    [[nodiscard]] bool RecordDrawCaptures(DrawContext& draw);
    [[nodiscard]] bool ResolveIndirectDraw(DrawContext& draw);
    /// Lets the GPU test the condition
    [[nodiscard]] bool ResolveDrawPredicate(DrawContext& draw);
    [[nodiscard]] bool UpdateDrawViewports(DrawContext& draw);
    void OpenDrawPass(DrawContext& draw);
    void UpdateDynamicState(DrawContext& draw);
    void UpdatePushConstants(DrawContext& draw);
    /// NXEMU_GPU_IR=verify: compares the state of the draw with the registers
    void VerifyDrawContext(const DrawContext& draw);
    void RecordDraw(DrawContext& draw);
    void FinishDraw(const DrawContext& draw, u64 bind_tick);

    /// Sizes the scratch buffers of an emulated geometry stage and fills its draw info
    [[nodiscard]] bool PrepareVtgDispatch(const VtgEmulation& vtg, VtgStageBindings& bindings,
                                          VtgArguments& arguments);
    /// Copies what an emulated geometry stage emits into the guest's feedback buffers
    void GatherVtgXfb(const VtgEmulation& vtg, const VtgStageBindings& bindings);
    [[nodiscard]] bool RecordVtgDispatch(
        GraphicsPipeline& pipeline, const VtgEmulation& vtg, const VtgStageBindings& bindings,
        const std::array<StageResources, NUM_PIPELINE_STAGES>& stages, VtgDispatch& out);

    struct RuntimeImageWriteState {
        StagingBufferRef mask{};
        u32 mask_words{};
        bool has_candidates{};
        std::vector<VideoCommon::ImageViewId> views;
    };

    using MetalComputeBatchTracker =
        VideoCommon::IR::ComputeBatchTracker<const MTL::Buffer*, const void*>;

    struct ComputeDispatchAccesses {
        static constexpr size_t MaxBuffers = 48;
        static constexpr size_t MaxImages = 24;
        using BufferSpan = MetalComputeBatchTracker::BufferSpan;
        using ImageSpan = MetalComputeBatchTracker::ImageSpan;

        std::array<BufferSpan, MaxBuffers> buffers{};
        std::array<ImageSpan, MaxImages> images{};
        size_t num_buffers{};
        size_t num_images{};
        bool untracked{};
        bool has_image_writes{};
        bool dynamic_image_reads{};

        void Reset() noexcept {
            num_buffers = 0;
            num_images = 0;
            untracked = false;
            has_image_writes = false;
            dynamic_image_reads = false;
        }

        void PushBuffer(const MTL::Buffer* buf, u64 off, u64 sz, u64 dev_addr, u64 dev_size,
                        bool is_write) noexcept {
            if (num_buffers >= MaxBuffers) {
                untracked = true;
                return;
            }
            buffers[num_buffers++] = BufferSpan{buf, off, sz, dev_addr, dev_size, is_write};
        }

        void PushImage(u32 img_id, bool is_write) noexcept {
            has_image_writes |= is_write;
            if (num_images >= MaxImages) {
                untracked = true;
                return;
            }
            images[num_images++] = ImageSpan{nullptr, img_id, is_write};
        }

        [[nodiscard]] std::span<const BufferSpan> Buffers() const noexcept {
            return std::span<const BufferSpan>(buffers.data(), num_buffers);
        }

        [[nodiscard]] std::span<const ImageSpan> Images() const noexcept {
            return std::span<const ImageSpan>(images.data(), num_images);
        }
    };

    [[nodiscard]] bool ConfigureComputeResources(
        const VideoCommon::IR::ComputeCommand& qmd, ComputePipeline& pipeline,
        StagingBufferRef& out_argument_buffer, StagingBufferRef& out_table_argument_buffer,
        std::array<u32, 6>& out_rescaling_masks,
        std::array<u32, BufferCache::MAX_WRITE_TRACK_SLOTS * 2>& out_write_tracking,
        u32& out_write_tracking_bytes, RuntimeImageWriteState& out_runtime_image_writes,
        ComputeDispatchAccesses& out_accesses, ComputePipeline** out_pipeline = nullptr);

    const VideoCommon::IR::DrawBlocks* ir_draw{};
    Tegra::GPU& m_gpu;
    Tegra::MaxwellDeviceMemoryManager& m_device_memory;
    const Device& m_device;
    MemoryAllocator& m_memory_allocator;
    Scheduler& m_scheduler;
    VideoCommon::ResourceLifetimeManager m_lifetime_manager;
    VideoCommon::Coherence::ManagerMode m_coherence_mode =
        VideoCommon::Coherence::Manager::DefaultMode();
    VideoCommon::Coherence::Manager m_coherence_manager{
        m_coherence_mode == VideoCommon::Coherence::ManagerMode::Verify};
    StagingBufferPool& m_staging_pool;

    /// Declared before the caches, which hold a reference to it.
    BlitImageHelper m_blit_image;

    TextureCacheRuntime m_texture_cache_runtime;
    TextureCache m_texture_cache;

    BufferCacheRuntime m_buffer_cache_runtime;
    BufferCache m_buffer_cache;

    PipelineCache m_pipeline_cache;
    /// Gathers the captured varyings into the guest's feedback buffers. The
    /// draw still renders after.
    bool RecordXfbCapture(GraphicsPipeline& pipeline, const GeometryEmulation& xfb,
                          Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology topology,
                          bool is_indexed, u32 count, u32 first_index, u32 base_vertex,
                          u32 num_instances,
                          const std::array<StageResources, NUM_PIPELINE_STAGES>& stages,
                          std::span<const BufferBinding> vertex_bindings, u32 enabled_vertex_slots);

    ArgumentBufferBuilder m_argument_buffer;
    TransformFeedback m_transform_feedback;

    /// Cumulative like the hardware counters, per stream since the guest asks
    /// each of the four separately (subreport picks it).
    std::array<u64, 4> m_xfb_primitives{};
    /// Base vertex and base instance of the draw being recorded.
    std::array<u32, 2> m_capture_draw_base{};
    std::array<u64, 4> m_xfb_bytes{};
    bool m_xfb_session_active{};
    std::array<u64, 4> m_xfb_session_addr{};
    Owned<MTL::Buffer> m_xfb_counter_buffer;
    std::array<bool, 4> m_xfb_vtg_pending{};
    std::array<u64, 4> m_xfb_vtg_tick{};
    std::array<bool, 4> m_xfb_gpu_counter_synced{true, true, true, true};

    void EnsureXfbCounterBuffer();
    void ResetXfbGpuCounters(u32 stream_mask, bool reset_bytes, bool reset_primitives);
    void SyncCpuXfbCountersToGpu(u32 stream_mask);
    void BeginOrSyncXfbSession();
    void ResolvePendingVtgXfbCounters(u32 stream);

    /// One captured varying to move to guest memory, in bytes.
    struct XfbCopy {
        u32 src_offset;
        u32 dst_offset;
        u32 components;
    };
    /// A capture recorded this frame, also written to guest RAM at TickFrame.
    struct PendingXfbGather {
        /// Borrowed from TransformFeedback's segment pool, not owned, so a
        /// capture never pins a fresh allocation in the residency set.
        MTL::Buffer* capture{};
        u64 tick{};
        u32 capture_stride;
        u32 vertices;
        struct Destination {
            u64 guest_address;
            /// Bytes the guest made available at guest_address. The write-back
            /// is clamped to it, an overrun lands in the next mesh.
            u64 guest_size;
            u32 out_stride;
            boost::container::small_vector<XfbCopy, 16> copies;
        };
        boost::container::small_vector<Destination, 4> destinations;
    };
    std::vector<PendingXfbGather> m_pending_xfb;

    enum class XfbDrain {
        /// Retire what the GPU has already finished. Never blocks.
        WhenComplete,
        /// Wait, then scatter into guest RAM. For anything that makes a capture
        /// visible to the guest.
        ForGuestRead,
        /// As ForGuestRead, at frame end. TickFrame relies on the wait to throttle.
        Throttle,
    };

    /// The guest-RAM gather this exists for is off (see XFB_WRITEBACK_ENABLED), so
    /// fences, queries and sync points no longer wait; that cost ~170 pipeline
    /// drains a frame.
    void DrainPendingXfb(XfbDrain drain);

    NullQueryCache m_query_cache;
    FenceManager m_fence_manager;

    /// So FlushCommands() can avoid committing an empty command buffer.
    u32 m_draw_counter{};
    /// True once any draw in the current frame wrote storage from the vertex stage (e.g. skinning).
    bool m_frame_had_vertex_storage_writes{};
    /// Submission tick of the last recorded draw/clear/dispatch. If a fence already
    /// flushed this tick, FlushCommands() skips a redundant empty submission.
    u64 m_last_draw_tick{};

    /// Opened just before the draw, so uploads can't close the encoder first.
    RenderPassState m_render_pass{};
    bool m_has_render_pass{};
    /// Framebuffer::ColorAliasMask of the pass in m_render_pass.
    u32 m_color_alias_mask{};
    std::array<u32, 8> m_color_alias_groups{};
    PipelineStateInputs m_pipeline_state_inputs{};
    const Framebuffer* m_current_framebuffer{};
    u64 m_rt_dirty_generation{};

    /// Slots ScratchUnwrittenAliases sent to scratch last, kept for draws that
    /// write none of a group so they do not split the pass.
    u32 m_alias_scratch{};
    /// What was last recorded for the worker, which only gets the changes
    ViewportCache m_viewports;
    DynamicState m_recorded_dynamic{};
    DrawPushConstants m_recorded_push{};
    Shader::Backend::SPIRV::PointerWindowWords m_recorded_pointer_windows{};
    bool m_dynamic_recorded{};
    bool m_push_recorded{};
    /// Windows over global memory the current draw's shaders reach through loaded pointers,
    /// filled by ConfigureGraphicsResources
    VideoCommon::PointerWindowBuilder m_pointer_window_builder;
    VideoCommon::PointerWindows m_pointer_windows{};
    /// The engine the viewports were made for
    const void* m_viewports_engine{};
    /// Render pass serial & attachment write mask already reported to TextureCache.
    u64 m_pass_marked_rt_serial{~0ull};
    u32 m_pass_marked_rt_mask{};
    const Framebuffer* m_alias_framebuffer{};

    AccelerateDMA m_accelerate_dma;
    /// Payloads waiting behind a fence, see Query.
    std::atomic<u32> m_payloads_held{0};
    /// Submission whose draws had their vertex buffer usage marked.
    u64 m_vertex_usage_tick{};
    /// Reused per-draw descriptor scratch vectors and sampler memoizer (matches Vulkan's
    /// GraphicsPipeline::sampler_lookup) so large bindless arrays (e.g. RE Engine 929-2644
    /// textures/stage) avoid repeated heap reallocations and redundant guest-memory TSC lookups.
    std::vector<VideoCommon::ImageViewInOut> m_scratch_views;
    std::vector<VideoCommon::SamplerId> m_scratch_samplers;
    Vulkan::DrawDescriptorCache<VideoCommon::SamplerId, 256> m_sampler_cache;
    /// Per-tick cache for Set 1 bindless texture/sampler tables so draws sharing
    /// the same guest TIC/TSC table skip rebuilding and re-hashing thousands of
    /// entries on every draw.
    struct DirectTableBinding {
        u32 count;
        Shader::TextureType type;
        bool is_multisample;

        bool operator==(const DirectTableBinding&) const = default;
    };
    struct DirectTable {
        StagingBufferRef buffer{};
        u32 slot_count{};
        std::bitset<128> rescaled{};
    };
    struct DirectTableCacheEntry {
        boost::container::small_vector<DirectTableBinding, 4> bindings;
        u64 tick{};
        u64 view_generation{};
        u64 table_version{};
        u32 runtime_sampler_count{};
        bool is_rescaling{};
        bool is_compute{};
        DirectTable table{};
    };
    DirectTable BuildDirectTextureTable(const CompactStageInfo& info,
                                        const VideoCommon::RuntimeTextureTable& table,
                                        bool track_rescaling, bool is_compute);
    std::array<DirectTableCacheEntry, 8> m_direct_table_cache{};
    u32 m_direct_table_cache_next{};
    u64 m_direct_table_rt_generation{};
    /// Per-tick cbuf-level cache for large Set 0 combined texture+sampler arrays
    /// (e.g. RE Engine's 256-928 element probe/decal arrays). Matching raw cbuf bytes
    /// lets Phase 1 push only the deduplicated unique TIC/TSC handles through
    /// FillGraphicsImageViews + CheckFeedbackLoop + GetGraphicsSamplerId, skipping
    /// >95% of redundant handle reads and view lookups while staying 100% exact on
    /// silent TIC/TSC mutations, CpuModified uploads, and feedback loops.
    struct LargeSet0ArrayCacheEntry {
        u64 tick{};
        u64 view_generation{};
        GPUVAddr cbuf_addr{};
        u32 cbuf_offset{};
        u32 stride{};
        u32 count{};
        u32 shift_left{};
        u32 mask{};
        u32 handle_or_const{};
        Shader::TextureType type{};
        bool is_multisample{};
        bool via_header_index{};
        bool is_rescaling{};
        bool desc_rescaled{};
        u64 slots_hash{};
        std::vector<u32> raw_handles;
        std::vector<u32> unique_tic_indices;
        std::vector<u32> unique_tsc_indices;
        std::vector<u16> elem_to_unique_tic;
        std::vector<u16> elem_to_unique_tsc;
        std::vector<VideoCommon::ImageViewId> unique_view_ids;
        std::vector<VideoCommon::SamplerId> unique_sampler_ids;
        std::vector<u64> slots;
    };
    std::array<LargeSet0ArrayCacheEntry, 16> m_large_set0_cache{};
    u32 m_large_set0_cache_next{};

    /// Submits queued readback copies promptly when leaving a CPU-read render target.
    void CommitPendingReadbacks();
    MetalComputeBatchTracker m_compute_batch;
    u64 m_last_compute_record_epoch{~0ull};
    u64 m_last_compute_tick{~0ull};
    u32 m_frame_draws{};
    u32 m_frame_skipped_draws{};
};

} // namespace Metal
